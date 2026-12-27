/* SPDX-License-Identifier: GPL-2.0 */
.section .data
prompt:
    .ascii "BLuSH> "
    prompt_len = . - prompt

help_msg:
    .ascii "Commands: version, fsys, uptime, help, exit\n"
    help_len = . - help_msg

unknown_msg:
    .ascii "Unknown command. Type 'help'.\n"
    unknown_len = . - unknown_msg

fs_path:
    .asciz "/proc/filesystems"

fs_err:
    .ascii "Failed to read /proc/filesystems\n"
    fs_err_len = . - fs_err

up_prefix:
    .ascii "Uptime (s): "
    up_pref_len = . - up_prefix

newline:
    .byte 10

.section .bss
    .lcomm in_buf, 64
    .lcomm uts_buf, 390
    .lcomm sys_buf, 112
    .lcomm fs_buf, 512
    .lcomm num_buf, 24

.section .text
.global _start

_start:
    movq (%rsp), %rax
    cmpq $1, %rax
    je .auto_selftest

.main_loop:
    movq $1, %rax
    movq $1, %rdi
    leaq prompt(%rip), %rsi
    movq $prompt_len, %rdx
    syscall

    xorq %rax, %rax
    xorq %rdi, %rdi
    leaq in_buf(%rip), %rsi
    movq $63, %rdx
    syscall
    cmpq $1, %rax
    jle .main_loop

    movl in_buf(%rip), %eax
    cmpl $0x74697865, %eax
    je .cmd_exit
    cmpl $0x706C6568, %eax
    je .cmd_help
    cmpl $0x73797366, %eax
    je .cmd_fsys
    cmpl $0x69747075, %eax
    je .cmd_uptime
    cmpl $0x73726576, %eax
    je .cmd_version

    movq $1, %rax
    movq $1, %rdi
    leaq unknown_msg(%rip), %rsi
    movq $unknown_len, %rdx
    syscall
    jmp .main_loop

.auto_selftest:
    call .do_version
    call .do_uptime
    jmp .cmd_exit

.cmd_help:
    movq $1, %rax
    movq $1, %rdi
    leaq help_msg(%rip), %rsi
    movq $help_len, %rdx
    syscall
    jmp .main_loop

.cmd_version:
    call .do_version
    jmp .main_loop

.do_version:
    movq $63, %rax
    leaq uts_buf(%rip), %rdi
    syscall
    leaq uts_buf+130(%rip), %rsi
    xorq %rdx, %rdx
.v_len:
    cmpb $0, (%rsi,%rdx)
    je .v_print
    incq %rdx
    jmp .v_len
.v_print:
    movq $1, %rax
    movq $1, %rdi
    syscall
    movq $1, %rax
    movq $1, %rdi
    leaq newline(%rip), %rsi
    movq $1, %rdx
    syscall
    ret

.cmd_uptime:
    call .do_uptime
    jmp .main_loop

.do_uptime:
    movq $99, %rax
    leaq sys_buf(%rip), %rdi
    syscall
    movq $1, %rax
    movq $1, %rdi
    leaq up_prefix(%rip), %rsi
    movq $up_pref_len, %rdx
    syscall
    movq sys_buf(%rip), %rax
    leaq num_buf+22(%rip), %rdi
    movb $10, 1(%rdi)
    movq $10, %rcx
.u_conv:
    xorq %rdx, %rdx
    divq %rcx
    addb $'0', %dl
    movb %dl, (%rdi)
    decq %rdi
    testq %rax, %rax
    jnz .u_conv
    incq %rdi
    leaq num_buf+24(%rip), %rdx
    subq %rdi, %rdx
    movq %rdi, %rsi
    movq $1, %rax
    movq $1, %rdi
    syscall
    ret

.cmd_fsys:
    movq $2, %rax
    leaq fs_path(%rip), %rdi
    xorq %rsi, %rsi
    syscall
    cmpq $0, %rax
    jl .fs_fail
    movq %rax, %r8
    xorq %rax, %rax
    movq %r8, %rdi
    leaq fs_buf(%rip), %rsi
    movq $511, %rdx
    syscall
    movq %rax, %r9
    movq $3, %rax
    movq %r8, %rdi
    syscall
    movq $1, %rax
    movq $1, %rdi
    leaq fs_buf(%rip), %rsi
    movq %r9, %rdx
    syscall
    jmp .main_loop

.fs_fail:
    movq $1, %rax
    movq $1, %rdi
    leaq fs_err(%rip), %rsi
    movq $fs_err_len, %rdx
    syscall
    jmp .main_loop

.cmd_exit:
    movq $60, %rax
    xorq %rdi, %rdi
    syscall
