; Copyright (c) 2026, Ronnie Sahlberg <ronniesahlberg@gmail.com>
; SPDX-License-Identifier: BSD-2-Clause
;
; NFS.EXE's startup, in place of the C library's: all a TSR needs of it
; is DS, a stack, a zeroed BSS and nfs_main(). Linked first, so that its
; _BSS comes first in BSS, and STACK, the resident part's stack, right
; after it. The install runs on a stack of its own, deeper than that
; one, that goes with the install code. Also the int86x() mTCP sends
; its packets with, smaller than the C library's.

.8086

DGROUP  group   _DATA, _BSS, STACK

_TEXT   segment byte public 'CODE'
_TEXT   ends
_DATA   segment word public 'DATA'
_DATA   ends
_BSS    segment word public 'BSS'
bss_start label byte
_BSS    ends
STACK   segment para stack 'STACK'
stack_lo label byte
        db      NFS_STACK dup (?)
stack_hi label byte
STACK   ends

        extrn   nfs_main_ : far
_DATA   segment
        extrn   __psp : word
        extrn   __STACKLOW : word
        extrn   __STACKTOP : word
_DATA   ends

_TEXT   segment
        assume  cs:_TEXT, ds:DGROUP

; Every object of the compact model asks for this, as the C library's
; startup defines it
        public  _small_code_
_small_code_ equ 0

; mTCP's statistics print with it, and nothing calls those: without this
; the linker would bring in stdio, and with it the C library's startup
        public  fprintf_
fprintf_:
        xor     ax, ax
        ret

; The C library's way to get DGROUP into DS
        public  __GETDS
__GETDS:
        push    ax
        mov     ax, DGROUP
        mov     ds, ax
        pop     ax
        ret

; int int86x(int n, const union REGS *in, union REGS *out, struct SREGS *s)
; n in AX, in in CX:BX, out and s on the stack, which we pop. Returns
; out->x.ax. REGS: ax bx cx dx si di cflag; SREGS: es cs ss ds.
        public  int86x_
int86x_:
        push    bp
        mov     bp, sp
        push    bx
        push    cx
        push    dx
        push    si
        push    di
        push    ds
        push    es
        mov     byte ptr cs:intn+1, al
        mov     ds, cx
        mov     si, bx
        push    word ptr [si+8]         ; in->si
        mov     ax, [si]
        mov     bx, [si+2]
        mov     cx, [si+4]
        mov     dx, [si+6]
        mov     di, [si+10]
        push    ax
        les     si, [bp+8]              ; s
        push    word ptr es:[si+6]      ; s->ds
        mov     es, es:[si]             ; s->es
        pop     ds
        pop     ax
        pop     si
        jmp     short intn              ; the new INT, not a prefetched one
intn:   int     0
        pushf
        push    bp
        mov     bp, sp
        add     bp, 18                  ; ours, past what we pushed
        push    si
        push    ds
        push    es
        push    ax
        lds     si, [bp+4]              ; out
        pop     word ptr [si]           ; ax
        mov     [si+2], bx
        mov     [si+4], cx
        mov     [si+6], dx
        mov     [si+10], di
        pop     bx                      ; es
        pop     cx                      ; ds
        pop     word ptr [si+8]         ; si
        pop     ax                      ; the handler's bp
        pop     ax                      ; flags
        and     ax, 1
        mov     [si+12], ax
        mov     ax, [si]
        lds     si, [bp+8]              ; s
        mov     [si], bx
        mov     [si+6], cx
        pop     es
        pop     ds
        pop     di
        pop     si
        pop     dx
        pop     cx
        pop     bx
        pop     bp
        ret     8
_TEXT   ends

; The install's stack, after its code. Compact model code takes SS to be
; DGROUP, so the stack is addressed from there, and must be within 64K
TSTACK  segment para public 'ISTACK'
        db      NFS_TSTACK dup (?)
TSTACK  ends

ITEXT   segment byte public 'ICODE'
        assume  cs:ITEXT, ds:DGROUP

        public  _cstart_
_cstart_:
        mov     ax, DGROUP
        mov     ds, ax
        mov     dx, TSTACK
        sub     dx, ax
        cmp     dx, 1000h - NFS_TSTACK / 16
        jae     too_far
        mov     cl, 4
        shl     dx, cl
        add     dx, NFS_TSTACK
        cli
        mov     ss, ax
        mov     sp, dx
        sti
        ; Zero BSS: es is still the PSP
        mov     bx, es
        mov     es, ax
        mov     di, offset DGROUP:bss_start
        mov     cx, offset DGROUP:stack_lo
        sub     cx, di
        xor     al, al
        cld
        rep     stosb
        mov     __psp, bx
        mov     __STACKLOW, offset DGROUP:stack_lo
        mov     __STACKTOP, offset DGROUP:stack_hi
        call    nfs_main_
        mov     ah, 4ch
        int     21h

too_far:
        push    cs
        pop     ds
        mov     dx, offset too_far_msg
        mov     ah, 9
        int     21h
        mov     ax, 4c01h
        int     21h
too_far_msg db 'NFS: built with too big an arena', 13, 10, '$'
ITEXT   ends

        end     _cstart_
