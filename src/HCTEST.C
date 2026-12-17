/* HCTEST <mode> - set a VESA mode, print text, dump the framebuffer to FB.BIN */
#include <dos.h>
#include <stdio.h>
#include <stdlib.h>

void tty(char* s) {
    union REGS r;
    while (*s) { r.h.ah = 0x0E; r.h.al = *s++; r.x.bx = 0x0007; int86(0x10, &r, &r); }
}

unsigned char info[256];
unsigned char buf[4096];

int main(int argc, char* argv[]) {
    union REGS r; struct SREGS s;
    unsigned mode = argc > 1 ? (unsigned)strtol(argv[1], NULL, 16) : 0x111;
    unsigned w, h, pitch, gran, bank, i;
    unsigned long total, off;
    FILE* f;
    char line[80];

    int dump_only = (argc > 1 && argv[1][0] == 'd');
    if (dump_only) { r.x.ax = 0x4F03; int86(0x10, &r, &r); mode = r.x.bx & 0x3FFF; goto dump; }
    r.x.ax = 0x4F02; r.x.bx = mode; int86(0x10, &r, &r);
    if (r.x.ax != 0x004F) { printf("mode %X failed\n", mode); return 1; }

    tty("HCTEXT test: BIOS teletype output\r\n");
    for (i = 1; i <= 33; i++) { sprintf(line, "Line %d of 33 - scrolling test\r\n", i); tty(line); }
    tty("Box: \xC9\xCD\xCD\xCD\xCB\xCD\xCD\xCD\xBB \xDA\xC4\xC4\xC2\xC4\xC4\xBF \xB0\xB1\xB2\xDB  Accents: \x82\x85\x87\x8A\x94\x81\r\n");
    printf("This line came through DOS (printf)\n");
    r.x.ax = 0x0200; r.x.bx = 0; r.x.dx = 0x0A14; int86(0x10, &r, &r);   /* row 10 col 20 */
    for (i = 0; i < 15; i++) {
        r.x.ax = 0x0900 | ("Colour attrib!!"[i]); r.x.bx = (i + 1) | 0x10 * (i & 7 ? 0 : 1);
        r.x.cx = 1; int86(0x10, &r, &r);
        r.x.ax = 0x0200; r.x.bx = 0; r.x.dx = 0x0A14 + i + 1; int86(0x10, &r, &r);
    }
    r.x.ax = 0x0200; r.x.bx = 0; r.x.dx = 0x0300; int86(0x10, &r, &r);   /* row 3 */
    tty("C:\\> _cursor position check");

dump:
    segread(&s); s.es = s.ds;
    r.x.ax = 0x4F01; r.x.cx = mode; r.x.di = (unsigned)info; int86x(0x10, &r, &r, &s);
    w = *(unsigned*)(info + 0x12); h = *(unsigned*)(info + 0x14);
    pitch = *(unsigned*)(info + 0x10); gran = *(unsigned*)(info + 4);
    f = fopen(argc > 2 ? argv[2] : "FB.BIN", "wb");
    fwrite(&w, 2, 1, f); fwrite(&h, 2, 1, f); fwrite(&pitch, 2, 1, f); fputc(info[0x19], f);
    total = (unsigned long)pitch * h;
    for (off = 0; off < total; off += 4096) {
        unsigned char far* p;
        bank = (unsigned)(off / (gran * 1024L));
        r.x.ax = 0x4F05; r.x.bx = 0; r.x.dx = bank; int86(0x10, &r, &r);
        p = (unsigned char far*)MK_FP(0xA000, (unsigned)(off - (unsigned long)bank * gran * 1024L));
        for (i = 0; i < 4096; i++) buf[i] = p[i];
        fwrite(buf, 1, 4096, f);
    }
    fclose(f);
    if (dump_only) return 0;
    r.x.ax = 0x0003; int86(0x10, &r, &r);
    return 0;
}
