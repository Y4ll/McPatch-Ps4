// Las 5 fotos de fondo (1280x720 RGB565) se meten DENTRO del programa con .incbin.
// Asi no dependen de leer archivos de /app0 (la PS4 no los encontraba).
#ifndef WALL_INC
#define WALL_INC "Media/"
#endif
#define EMB(n)                                                                                      \
    __asm__(".section .rodata\n.balign 16\n.globl wall_bin_" #n "\nwall_bin_" #n ":\n.incbin \"" WALL_INC "wall" #n ".bin\"\n" \
            ".globl wall_bin_" #n "_end\nwall_bin_" #n "_end:\n.text\n");
EMB(0) EMB(1) EMB(2) EMB(3) EMB(4)
