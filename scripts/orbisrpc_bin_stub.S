/* orbisrpc_bin_stub.S - 512-byte loader prepended to the embedded payload ELF
 * to produce the raw orbisRPC.bin used by GoldHEN 14+.
 *
 * GoldHEN 14+ refuses/mis-loads a plain PS4 ELF in some loaders, but executes a
 * raw .bin at a mapped base. This stub is position independent: rbx points at
 * file offset 0x200 (the embedded ELF), it maps the PT_LOAD segments into a
 * writable/executable anonymous mapping, applies R_X86_64_RELATIVE relocations
 * from SHT_RELA sections, then jumps to the embedded entry point.
 *
 * The three message symbols are absolute offsets appended after the ELF by
 * scripts/build_bin.py and resolved with ld.lld --defsym.
 */
    .intel_syntax noprefix
    .section .text
    .globl _start
_start:
    push    rbp
    mov     rbp, rsp
    push    r15
    push    r14
    push    r13
    push    r12
    push    rbx
    and     rsp, -16
    sub     rsp, 0x10
    lea     rbx, [rip + 0x1e4]        /* embedded ELF at file offset 0x200 */
    cmp     byte ptr [rbx], 0x7f
    jne     .Lbad
    cmp     byte ptr [rbx+1], 0x45
    jne     .Lbad
    cmp     byte ptr [rbx+2], 0x4c
    jne     .Lbad
    cmp     byte ptr [rbx+3], 0x46
    jne     .Lbad

    mov     r13, qword ptr [rbx+0x20] /* e_phoff */
    lea     rax, [rbx+r13]            /* program headers */
    mov     r15, qword ptr [rbx+0x28] /* e_shoff */
    add     r15, rbx                  /* section headers */
    movzx   ecx, word ptr [rbx+0x38]  /* e_phnum */
    imul    r12, rcx, 0x38            /* sizeof(Elf64_Phdr) */
    push    -1
    pop     r14                       /* min vaddr = -1 */
    xor     esi, esi                  /* max end = 0 */
    xor     ecx, ecx
.Lphdr_loop:
    cmp     r12, rcx
    je      .Lmap
    cmp     dword ptr [rax+rcx], 1    /* PT_LOAD */
    jne     .Lphdr_next
    mov     rdx, qword ptr [rax+rcx+0x10] /* p_vaddr */
    cmp     rdx, r14
    cmovb   r14, rdx
    add     rdx, qword ptr [rax+rcx+0x28] /* p_memsz */
    cmp     rdx, rsi
    cmova   rsi, rdx
.Lphdr_next:
    add     rcx, 0x38
    jmp     .Lphdr_loop

.Lbad:
    lea     rsi, [rip + msg_bad]
    push    7
    pop     rdi
    mov     eax, 0x259                /* klog */
    xor     edx, edx
    syscall
.Lreturn:
    lea     rsp, [rbp-0x28]
    pop     rbx
    pop     r12
    pop     r13
    pop     r14
    pop     r15
    pop     rbp
    ret

.Lmap:
    mov     rax, -0x4000
    and     r14, rax                  /* page-align min vaddr down */
    add     rsi, 0x3fff
    and     rsi, rax                  /* page-align max end up */
    sub     rsi, r14                  /* total size */
    push    7                         /* PROT_READ|WRITE|EXEC */
    pop     rdx
    push    -1                        /* fd = -1 */
    pop     r8
    mov     r10d, 0x1002              /* MAP_PRIVATE|MAP_ANON */
    mov     eax, 0x1dd                /* mmap */
    xor     edi, edi
    xor     r9d, r9d
    syscall
    setnc   cl
    mov     r8, rax
    neg     r8
    test    cl, cl
    cmovne  r8, rax
    test    r8, r8
    js      .Lmmap_failed

    xor     edx, edx
    xor     eax, eax
    mov     rcx, rsi
    mov     rdi, r8
    rep stosb                         /* zero the mapping */

    lea     rax, [rbx+r13]
    add     rax, 0x20
    cmp     r12, rdx
    je      .Lreloc_init
.Lcopy_loop:
    cmp     dword ptr [rax+rdx-0x20], 1
    jne     .Lcopy_next
    mov     rcx, qword ptr [rax+rdx]  /* p_filesz */
    test    rcx, rcx
    je      .Lcopy_next
    mov     rdi, qword ptr [rax+rdx-0x10]
    sub     rdi, r14
    add     rdi, r8
    mov     rsi, qword ptr [rax+rdx-0x18]
    add     rsi, rbx
    rep movsb
.Lcopy_next:
    add     rdx, 0x38
    jmp     .Lcopy_loop

.Lreloc_init:
    movzx   ecx, word ptr [rbx+0x3c]  /* e_shnum */
    xor     esi, esi
    push    0x18
    pop     rdi                       /* sizeof(Elf64_Rela) */
.Lsh_loop:
    cmp     rsi, rcx
    je      .Ljump
    mov     rax, rsi
    shl     rax, 6                    /* sizeof(Elf64_Shdr) */
    cmp     dword ptr [r15+rax+4], 4  /* SHT_RELA */
    jne     .Lsh_next
    add     rax, r15
    mov     r9, qword ptr [rax+0x18]  /* sh_offset */
    mov     rax, qword ptr [rax+0x20] /* sh_size */
    xor     edx, edx
    div     rdi
    lea     rdx, [rbx+r9]
    add     rdx, 0x10                 /* &rela[0].r_addend */
.Lrel_progress:
    sub     rax, 1
    jc      .Lsh_next
.Lrel_loop:
    cmp     dword ptr [rdx-8], 8      /* R_X86_64_RELATIVE */
    jne     .Lrel_next
    mov     r9, qword ptr [rdx-0x10]  /* r_offset */
    mov     r10, qword ptr [rdx]      /* r_addend */
    sub     r10, r14
    add     r10, r8
    sub     r9, r14
    mov     qword ptr [r8+r9], r10
.Lrel_next:
    add     rdx, 0x18
    jmp     .Lrel_progress
.Lsh_next:
    inc     rsi
    jmp     .Lsh_loop

.Ljump:
    lea     rsi, [rip + msg_jump]
    push    7
    pop     rdi
    mov     eax, 0x259
    xor     edx, edx
    syscall
    mov     rax, qword ptr [rbx+0x18] /* e_entry */
    sub     rax, r14
    add     r8, rax
    call    r8
    jmp     .Lreturn

.Lmmap_failed:
    lea     rsi, [rip + msg_mmap]
    push    7
    pop     rdi
    mov     eax, 0x259
    xor     edx, edx
    syscall
    jmp     .Lreturn
