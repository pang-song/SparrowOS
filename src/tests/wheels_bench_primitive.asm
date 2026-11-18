; wheels_bench_primitive.asm — wheels_host_test 的旧 asm 原语基准
;
; 复制自 wheels.asm 在 047fadb 之前的 memmove 重叠慢路径：
; 逐字节倒序循环（不碰 DF）。只用于性能对比，不参与内核构建。
;
; void *bench_memmove_primitive_asm(void *dest, const void *src, size_t n)

section .text
bits 64

global bench_memmove_primitive_asm
bench_memmove_primitive_asm:
    mov     rax, rdi            ; 返回值 = dest
    test    rdx, rdx
    jz      .done

    cmp     rdi, rsi
    jbe     .forward

    mov     rcx, rsi
    add     rcx, rdx
    cmp     rcx, rdi
    jbe     .forward

    ; 重叠：逐字节倒序
    mov     rcx, rdx
.back:
    dec     rcx
    mov     r8b, [rsi + rcx]
    mov     [rdi + rcx], r8b
    test    rcx, rcx
    jnz     .back
    ret

.forward:
    mov     rcx, rdx
    cld
    rep movsb
.done:
    ret
