#
# This file is distributed under the MIT License. See LICENSE.md for details.
#
# A direct call whose call-site prototype has the same register arguments as
# the callee's own prototype plus extra stack arguments stays a direct call in
# EnforceABI (which compares only register signatures). SegregateStackAccesses
# must build the call and zip its arguments against the call site's prototype
# rather than the callee's own function type, otherwise the extra stack
# arguments are truncated and Clifter aborts on the argument count mismatch.
#
# RUN: clang --target=x86_64-pc-windows-msvc -c %s -o %t.obj
# RUN: lld-link /entry:caller /export:caller /export:callee /subsystem:console /nodefaultlib /out:%t %t.obj
# RUN: rm -rf %t.p && mkdir -p %t.p
# RUN: cd %t.p && %root/bin/revng project --storage-provider 'local://?inline' init --no-initial-auto-analysis %t
# RUN: cd %t.p && %root/bin/revng project --storage-provider 'local://?inline' analyze parse-binary -o /dev/null
# RUN: cd %t.p && %root/bin/revng project --storage-provider 'local://?inline' analyze detect-abi -o /dev/null
# RUN: python3 %S/direct-call-extra-stack-args.py %t.p/revng.yml \
# RUN:   $(printf '%%x' $((0x140001000 + 0x$(llvm-nm %t.obj | awk '$3 == "caller" { print $1 }')))) \
# RUN:   $(printf '%%x' $((0x140001000 + 0x$(llvm-nm %t.obj | awk '$3 == "callee" { print $1 }'))))
# RUN: cd %t.p && %root/bin/revng project --storage-provider 'local://?inline' analyze detect-stack-size -o /dev/null
# RUN: cd %t.p && %root/bin/revng project --storage-provider 'local://?inline' analyze convert-functions-to-cabi -o /dev/null
# RUN: cd %t.p && %root/bin/revng project --storage-provider 'local://?inline' artifact emit-c-as-single-file -o %t.ptml
# RUN: %root/bin/revng ptml --plain %t.ptml | FileCheck %s
#
# CHECK-LABEL: generic64_t callee(generic64_t argument_0, generic64_t argument_1, generic64_t argument_2, generic64_t argument_3) {
# CHECK-LABEL: caller(void) {
# CHECK: (11ULL, 22ULL, 33ULL, 44ULL, 55ULL, 66ULL);

    .intel_syntax noprefix
    .text

    .p2align 4
    .globl callee
callee:
    mov rax, rcx
    add rax, rdx
    add rax, r8
    add rax, r9
    ret

    .p2align 4
    .globl caller
caller:
    sub rsp, 0x38
    mov qword ptr [rsp + 0x28], 66
    mov qword ptr [rsp + 0x20], 55
    mov r9d, 44
    mov r8d, 33
    mov edx, 22
    mov ecx, 11
    call callee
    add rsp, 0x38
    ret
