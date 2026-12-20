#!/bin/bash
# generate.sh NAME RUNTIME_LAUNCHER: emit C for NAME.so with rev.ng and compile it into out-NAME-RUNTIME/recovered.so,
# with the hl-node project's runtime library (rr_* operations), generated LLVM intrinsic wrappers, the QEMU helpers,
# the import shims in imports.c, the segments' initial bytes from the binary (segment_init.py), and aborting stubs for
# the wrappers of helpers rev.ng does not inline, whose bodies the C does not contain.
set -u
D=$(cd "$(dirname "$0")" && pwd)
S=$D/support
ORCHESTRA=${ORCHESTRA:-$HOME/.local/share/revng/orchestra/root}
export ORCHESTRA
name=$1; R=$2; tag=$(basename "$(dirname "$(dirname "$(dirname "$(dirname "$R")")")")")
out=$D/out-$name-$tag; rm -rf "$out"
# QEMU helpers the recovered C calls that the support objects do not define
$D/extra_helpers.sh "$R" $D/extra-helpers-$name-$tag.o helper_cc_compute_c helper_cc_compute_all helper_packsswb_xmm
PYTHONPATH=$S $ORCHESTRA/bin/python3 $D/run_revng_control.py \
  $D/$name.so "$out" --revng "$R" --cc "$(which clang)" --intrinsic-wrappers \
  --link $S/revng_runtime_library.c --link $S/tcg-with-data.o --link $S/revng_runtime_traps.c \
  --link $D/imports.c --link $D/extra-helpers-$name-$tag.o
# The harness initializes segments only from a prepared model and does not define helper wrappers: relink with the
# segments' bytes and the stubs, whether or not the harness's own link succeeded
python3 $D/segment_init.py "$out/project/revng.yml" $D/$name.so "$out/segment-init.c" && python3 - "$out" "$R" "$D" "$tag" <<'PY'
import json, re, subprocess, sys
out, launcher, here, tag = sys.argv[1:5]
names = sorted(set(re.findall(r"\b(helper_\w+_wrapper)\(", open(f"{out}/helpers.h").read())))
stubs = ["#include <math.h>", "#include <stdio.h>", "#include <stdlib.h>"] + [
    f'void {n}(void) {{ fputs("unsupported helper wrapper {n}\\n", stderr); abort(); }}' for n in names]
# A stack pointer placeholder rev.ng leaves where it could not segregate a stack access
stubs.append("unsigned long revng_undefined_local_sp(void) { return 0; }")
# QEMU's CPUID emulation, which helper_cpuid calls: the host's answers, which the original code sees too
stubs.append("void cpu_x86_cpuid(void *env, unsigned index, unsigned count, unsigned *a, unsigned *b, unsigned *c, "
             "unsigned *d) { (void)env; __asm__ volatile(\"cpuid\" : \"=a\"(*a), \"=b\"(*b), \"=c\"(*c), \"=d\"(*d) "
             ": \"a\"(index), \"c\"(count)); }")
# The runtime function the fork's helper_cpuid calls: the host's answers too
stubs.append("void revng_cpuid(unsigned leaf, unsigned subleaf, unsigned *a, unsigned *b, unsigned *c, unsigned *d) "
             "{ __asm__ volatile(\"cpuid\" : \"=a\"(*a), \"=b\"(*b), \"=c\"(*c), \"=d\"(*d) "
             ": \"a\"(leaf), \"c\"(subleaf)); }")
stubs.append("unsigned long revng_xgetbv(unsigned ecx) { unsigned a, d; __asm__ volatile(\"xgetbv\" : \"=a\"(a), "
             "\"=d\"(d) : \"c\"(ecx)); return ((unsigned long) d << 32) | a; }")
# glibc's old classification entry points, which QEMU's softfloat calls and current glibc keeps for existing
# binaries only
stubs.append("int __fpclassify(double x) { return fpclassify(x); }")
stubs.append("int __fpclassifyf(float x) { return fpclassify(x); }")
# The C calls softfloat routines without their last argument, the floating point status, and with floating point
# types where QEMU has their bits in integers: adapt the calls
bits = {"float64_t": "uint64_t", "float32_t": "uint32_t"}
# The helper bitcode reaches CPU state through its address relative to the constant @env, so the status is passed at
# the address of the SSE status in that CPU state, which the C's float operations come from
orchestra = __import__("os").environ["ORCHESTRA"]
rt = __import__("os").path.dirname(__import__("os").path.dirname(launcher))
ir = subprocess.run([f"{orchestra}/bin/llvm-dis", f"{rt}/share/revng/libtcg-helpers-full-x86_64.bc", "-o", "-"],
                    capture_output=True, text=True, check=True).stdout
env = int(re.search(r"^@env = constant i64 (\d+)", ir, re.M)[1])
field = re.search(r"%sse_status[.\d]* = getelementptr inbounds %struct\.CPUArchState, ptr %env, i32 0, i32 (\d+)", ir)[1]
probe = "\n".join(re.findall(r"^(?:target datalayout .*|%\S+ = type .*)$", ir, re.M)) + (
    f"\ndefine i64 @offset() {{\n  %p = getelementptr %struct.CPUArchState, ptr null, i32 0, i32 {field}\n"
    "  %i = ptrtoint ptr %p to i64\n  ret i64 %i\n}\n")
folded = subprocess.run([f"{orchestra}/lib64/llvm/llvm/bin/opt", "-S", "-passes=instcombine"], input=probe,
                        capture_output=True, text=True, check=True).stdout
offset = int(re.search(r"ret i64 (\d+)", folded)[1])
status = f"(void *) {env + offset}UL"
shims, renames = [], []
for result, name, arguments in re.findall(r"^(\w+) ((?:u?int\d+|float\d+|floatx80)_\w+)\(([^()*]*)\);$", open(f"{out}/helpers.h").read(), re.M):
    types = [] if arguments.strip() in ("", "void") else [t.strip() for t in arguments.split(",")]
    formal = ", ".join(f"{t} a{i}" for i, t in enumerate(types)) or "void"
    actual = "".join((f"to_bits_{t}(a{i}), " if t in bits else f"a{i}, ") for i, t in enumerate(types))
    call = f"{name}({actual}{status})"
    shims += [f"{bits.get(result, result)} {name}({', '.join([bits.get(t, t) for t in types] + ['void *'])});",
              f"{result} revng_shim_{name}({formal}) {{ return {f'from_bits_{result}({call})' if result in bits else call}; }}"]
    renames.append(f"-D{name}=revng_shim_{name}")
prelude = """#include <stdint.h>
#include <string.h>
typedef double float64_t;
typedef float float32_t;
static uint64_t to_bits_float64_t(float64_t v) { uint64_t r; memcpy(&r, &v, 8); return r; }
static uint32_t to_bits_float32_t(float32_t v) { uint32_t r; memcpy(&r, &v, 4); return r; }
static float64_t from_bits_float64_t(uint64_t v) { float64_t r; memcpy(&r, &v, 8); return r; }
static float32_t from_bits_float32_t(uint32_t v) { float32_t r; memcpy(&r, &v, 4); return r; }
"""
open(f"{out}/float-shims.c", "w").write(prelude + "\n".join(shims) + "\n")
open(f"{out}/wrapper-stubs.c", "w").write("\n".join(stubs) + "\n")
argv = json.load(open(f"{out}/report.json"))["commands"][-1]["argv"]
argv[argv.index("-o"):argv.index("-o")] = renames
shim_object = f"{out}/float-shims.o"
subprocess.run([argv[0], "-c", "-fPIC", "-O1", "-w", f"{out}/float-shims.c", "-o", shim_object], check=True)
argv[argv.index("-o"):argv.index("-o")] = [f"{out}/segment-init.c", f"{out}/wrapper-stubs.c", shim_object]
# libm, for the softfloat routines extracted below
argv.append("-lm")
result = subprocess.run(argv, capture_output=True, text=True)
# Functions the C calls that the runtime's helper bitcode defines, such as QEMU's softfloat routines that the
# floating point helpers call: compile them from the bitcode and link again
missing = sorted(set(re.findall(r"undefined reference to `([^']+)'", result.stderr)))
if result.returncode and missing:
    rt = __import__("os").path.dirname(__import__("os").path.dirname(launcher))
    defined = set(subprocess.run([__import__("os").environ["ORCHESTRA"] + "/bin/llvm-nm", "--defined-only",
                                  f"{rt}/share/revng/libtcg-helpers-full-x86_64.bc"], capture_output=True,
                                 text=True).stdout.split())
    extract = [m for m in missing if m in defined]
    if extract:
        extra = f"{out}/extra-from-bitcode.o"
        subprocess.run([f"{here}/extra_helpers.sh", launcher, extra, *extract], check=True)
        argv[argv.index("-o"):argv.index("-o")] = [extra]
        result = subprocess.run(argv, capture_output=True, text=True)
        print("compiled from the helper bitcode:", " ".join(extract))
    # QEMU's softfloat comparisons are inline, so the bitcode may hold no copy of one the C calls: define those here
    relations = {"eq": "x == y", "le": "x <= y", "lt": "x < y", "unordered": "x != x || y != y"}
    compare = {m: re.fullmatch(r"(float(32|64))_(eq|le|lt|unordered)(_quiet)?", m) for m in missing if m not in defined}
    compare = {m: match for m, match in compare.items() if match}
    if compare:
        source = prelude + "".join(
            f"uint8_t {m}(uint{w}_t a, uint{w}_t b, void *status) {{ {t}_t x = from_bits_{t}_t(a), y = from_bits_{t}_t(b); "
            f"(void)status; return {relations[r]}; }}\n" for m, (t, w, r, _) in ((m, g.groups()) for m, g in compare.items()))
        open(f"{out}/float-comparisons.c", "w").write(source)
        comparisons = f"{out}/float-comparisons.o"
        subprocess.run([argv[0], "-c", "-fPIC", "-O1", "-w", f"{out}/float-comparisons.c", "-o", comparisons], check=True)
        argv[argv.index("-o"):argv.index("-o")] = [comparisons]
        result = subprocess.run(argv, capture_output=True, text=True)
        print("defined by the harness:", " ".join(compare))
print("stubbed wrappers:", " ".join(names) or "none")
if result.returncode:
    print("\n".join(l for l in result.stderr.splitlines() if "undefined reference" in l or "error" in l)[:3000])
sys.exit(result.returncode)
PY
rc=$?
echo "rc=$rc out=$out"
