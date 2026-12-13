#
# This file is distributed under the MIT License. See LICENSE.md for details.
#
# `start` stores what `get_one` returns and calls `report` when it is 0.
# `get_one` sets eax to 1 and calls `check`, which returns when its cookie
# matches and otherwise jumps to `report`, as MSVC's stack cookie check jumps
# to __report_gsfailure. `report` calls a function that returns, as
# TerminateProcess does in the program's view, and then returns. The model
# declares `report` NoReturn, as a user or an importer that knows MSVC's
# runtime would, and the analysis keeps that whatever paths it sees reach a
# return: `check` then returns nothing on any path, and `get_one` returns its
# own 1 rather than what `check` returned.
#
# RUN: clang --target=x86_64-pc-windows-msvc -c %s -o %t.obj
# RUN: lld-link /entry:start /subsystem:console /nodefaultlib /out:%t %t.obj
# RUN: rm -rf %t.p && mkdir -p %t.p
# RUN: cd %t.p && %root/bin/revng project --storage-provider 'local://?inline' init --no-initial-auto-analysis %t
# RUN: cd %t.p && %root/bin/revng project --storage-provider 'local://?inline' analyze parse-binary -o /dev/null
# RUN: python3 %S/model-noreturn.py %t.p/revng.yml \
# RUN:   $(printf '%%x' $((0x140001000 + 0x$(llvm-nm %t.obj | awk '$3 == "report" { print $1 }'))))
# RUN: cd %t.p && %root/bin/revng project --storage-provider 'local://?inline' analyze detect-abi -o /dev/null
# RUN: cd %t.p && %root/bin/revng project --storage-provider 'local://?inline' analyze detect-stack-size -o /dev/null
# RUN: cd %t.p && %root/bin/revng project --storage-provider 'local://?inline' analyze convert-functions-to-cabi -o /dev/null
# RUN: cd %t.p && %root/bin/revng project --storage-provider 'local://?inline' artifact emit-c-as-single-file -o %t.ptml
# RUN: %root/bin/revng ptml --plain %t.ptml | FileCheck %s
#
# CHECK: generic64_t function_0x{{[0-9a-f]+}}_Code_x86_64(void) {
# CHECK-NEXT: function_0x{{[0-9a-f]+}}_Code_x86_64(*(generic64_t *) &segment_2);
# CHECK-NEXT: return 1

    .intel_syntax noprefix
    .text
    .globl start
start:
    sub rsp, 40
    call get_one
    mov dword ptr [rip + result], eax
    test eax, eax
    jnz done
    call report
done:
    add rsp, 40
    ret

    .globl get_one
get_one:
    sub rsp, 40
    mov eax, 1
    mov rcx, qword ptr [rip + cookie]
    call check
    add rsp, 40
    ret

    .globl check
check:
    cmp rcx, qword ptr [rip + cookie]
    jne fail
    ret
fail:
    jmp report

    .globl report
report:
    sub rsp, 40
    call terminate
    add rsp, 40
    ret

    .globl terminate
terminate:
    xor eax, eax
    ret

    .data
cookie:
    .quad 0x2b992ddfa232
result:
    .long 0
