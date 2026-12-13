# Freestanding direct-boot test for protected mode and packed operations.
.intel_syntax noprefix
.code32
.text
.global _start
_start:
    cli
    cld
    cmp esi,0x90000
    jne failed
    mov esp,0x8fff0
    call across_page
    cmp eax,0x55abcdef
    jne failed
    call patch_me
    cmp eax,1
    jne failed
    mov dword ptr [patch_me + 1], 7
    call patch_me
    cmp eax,7
    jne failed
    mov eax,0x10203040
    movd mm1,eax
    psrlq mm1,14
    movd edx,mm1
    cmp edx,0x4080
    jne failed
    mov edi,0x400000
    movq [edi],mm1
    emms
    movq xmm2,[edi]
    paddd xmm2,xmm2
    movq [edi+8],xmm2
    cmp dword ptr [edi+8],0x8100
    jne failed
    mov ecx,97
    lock xadd [edi+8],ecx
    cmp ecx,0x8100
    jne failed
    cmp dword ptr [edi+8],0x8161
    jne failed
    mov eax,0x11223344
    movd mm0,eax
    mov eax,0x55667788
    movd mm1,eax
    palignr mm0,mm1,7
    movd eax,mm0
    cmp eax,0x22334400
    jne failed
    emms
    mov eax,0x01020304
    movd xmm2,eax
    mov eax,0x80000103
    movd xmm3,eax
    pshufb xmm2,xmm3
    movd eax,xmm2
    cmp eax,0x00040301
    jne failed
    mov eax,-1
    mov ebx,0x34333231
    crc32 eax,ebx
    mov ebx,0x38373635
    crc32 eax,ebx
    mov bl,57
    crc32 eax,bl
    not eax
    cmp eax,0xe3069283
    jne failed
    mov eax,0xff008001
    popcnt ecx,eax
    jz failed
    cmp ecx,10
    jne failed
    mov esi,offset passed
    jmp output
failed:
    mov esi,offset error
output:
    mov dx,0x3f8
again:
    lodsb
    test al,al
    jz done
    out dx,al
    jmp again
done:
    hlt
passed: .asciz "LAYER32 OK"
error: .asciz "LAYER32 FAILED"
patch_me:
    mov eax,1
    ret
# A four-byte immediate straddling a code-page boundary.
.org 4093
across_page:
    mov eax,0x55abcdef
    ret
