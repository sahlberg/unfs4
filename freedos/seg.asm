; Copyright (c) 2026, Ronnie Sahlberg <ronniesahlberg@gmail.com>
; SPDX-License-Identifier: BSD-2-Clause
;
; The segments that come after the program's data and stack, in the
; order Makefile.freedos links them: the arena, the install code (init.c,
; segment ITEXT), and the end of it all. See nfs.h.

.8086

ARENA   segment para public 'ARENA'
        public  _arena
_arena  label   byte
        db      NFS_ARENA dup (?)
ARENA   ends

; init.c cannot call the C library, which is in _TEXT: these are its
; calls to DOS. void xint21(struct xregs __far *r), and xint2f, with
; r in DX:AX: ax bx cx dx si di ds es, then the carry flag out.
ITEXT   segment byte public 'ICODE'
        assume  cs:ITEXT

        public  xint21_, xint2f_
intno   db      21h

xint21_:
        mov     byte ptr cs:intno, 21h
        jmp     short common
xint2f_:
        mov     byte ptr cs:intno, 2fh
common:
        push    bx
        push    cx
        push    si
        push    di
        push    bp
        push    ds
        push    es
        push    dx
        push    ax                      ; [sp] -> r
        mov     ds, dx
        mov     si, ax
        mov     ax, [si]
        mov     bx, [si+2]
        mov     cx, [si+4]
        mov     dx, [si+6]
        mov     di, [si+10]
        mov     es, [si+14]
        push    word ptr [si+12]
        mov     si, [si+8]
        pop     ds
        cmp     byte ptr cs:intno, 21h
        jne     do2f
        int     21h
        jmp     short done
do2f:   int     2fh
done:
        push    ds
        push    si
        mov     bp, sp
        lds     si, [bp+4]
        pop     word ptr [si+8]
        pop     word ptr [si+12]
        mov     [si], ax
        mov     [si+2], bx
        mov     [si+4], cx
        mov     [si+6], dx
        mov     [si+10], di
        mov     [si+14], es
        mov     ax, 0
        adc     ax, 0
        mov     [si+16], ax
        pop     ax
        pop     dx
        pop     es
        pop     ds
        pop     bp
        pop     di
        pop     si
        pop     cx
        pop     bx
        ret
ITEXT   ends

IEND    segment para public 'IEND'
        public  _image_end
_image_end label byte
IEND    ends

        end
