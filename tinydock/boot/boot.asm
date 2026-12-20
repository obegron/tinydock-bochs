; tinydock boot sector: ask the emulator to load the host's Linux kernel
; (port 0x0a7d, see td_load_linux in bochs/wasm.cc), then enter its real-mode
; setup code at 0x9020:0 as a boot loader would.
bits 16
org 0x7c00
start:
    cli
    xor ax, ax
    mov ds, ax
    mov ss, ax
    mov sp, 0x7c00
    mov dx, 0x0a7d
    mov al, 1
    out dx, al          ; load kernel and boot line into RAM
    in al, dx           ; 0: loaded
    test al, al
    jnz fail
    mov ax, 0x9000
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax
    mov sp, 0xe000
    jmp 0x9020:0x0000
fail:
    hlt
    jmp fail
times 510-($-$$) db 0
dw 0xaa55
