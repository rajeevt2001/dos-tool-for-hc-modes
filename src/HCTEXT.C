/*
 * HCTEXT - DOS text output in VESA hi-colour graphics modes (TSR)
 *
 * When a 15/16/24/32-bit VESA mode is active, HCTEXT takes over the
 * video BIOS text functions (INT 10h AH=02,03,06,07,08,09,0A,0E,13) and
 * draws characters with a VGA ROM font (8x8, 8x16 or 9x16, set in
 * HCTEXT.CFG) straight into the banked framebuffer. In every other mode it just passes calls to the BIOS.
 *
 * Copyright (c) 2026 rajeevt2001 - MIT License (see LICENSE)
 * Written by rajeevt2001 with Claude (Anthropic's AI assistant)
 * Build: Turbo C++ 3.0, tiny model:  tcc -mt hctext.c
 */
#include <dos.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define VERSION "1.1"

unsigned _stklen = 1024;     /* startup stack (install code only) */
unsigned _heaplen = 1024;    /* small (keeps little resident) but enough for fopen */

/* --- Resident data --- */
char signature[] = "HCTEXT-TSR";
typedef void interrupt (*vecptr)(void);
vecptr old10;
unsigned my_psp;

volatile unsigned char busy = 0;    /* inside our own code: pass calls through */
unsigned char active = 0;           /* a hi-colour mode is on */

/* Copies of the caller's registers, for the worker */
unsigned g_ax, g_bx, g_cx, g_dx, g_es, g_bp;

/* Private stack: DOS may call INT 10h on its own small stack */
#define OWN_STACK 1536
unsigned char own_stack[OWN_STACK];
unsigned stack_top;
unsigned saved_ss, saved_sp;

/* Current mode */
unsigned scr_w, scr_h, pitch, bypp, cols, rows, win_seg;
unsigned long gran;                 /* window granularity in bytes */
int cur_bank = -1;
/* Font: 8x8, 8x16 or 9x16 (the 8x16 font plus the ROM's 9-dot replacements) */
#define FONT_8X8  0
#define FONT_8X16 1
#define FONT_9X16 2
unsigned char font_type = FONT_8X16;
unsigned cell_w = 8, cell_h = 16;
unsigned char far* font;            /* 8x16, or 8x8 characters 0-127 */
unsigned char far* font_hi;         /* 8x8 characters 128-255 */
unsigned char far* alt9;            /* 9x16 replacement table: char, 16 rows; ends with 0 */
unsigned char relayout = 0;         /* font changed while resident: redo the text grid */
unsigned char modeinfo[256];
unsigned long pal[16];              /* the 16 text colours, packed for this mode */
unsigned char line_buf[5120];       /* one pixel row (1280 x 32-bit) */
unsigned char cursor_shown = 0;
unsigned cursor_pos;

static const unsigned char rgb16[16][3] = {
    {0,0,0}, {0,0,170}, {0,170,0}, {0,170,170}, {170,0,0}, {170,0,170}, {170,85,0}, {170,170,170},
    {85,85,85}, {85,85,255}, {85,255,85}, {85,255,255}, {255,85,85}, {255,85,255}, {255,255,85}, {255,255,255}
};

#define BDA_CURSOR (*(unsigned far*)MK_FP(0x40, 0x50))

void set_grid(void);

/* --- Framebuffer access --- */
void set_bank(unsigned unit) {
    union REGS r;
    if ((int)unit == cur_bank) return;
    r.x.ax = 0x4F05;
    r.x.bx = 0;
    r.x.dx = unit;
    int86(0x10, &r, &r);            /* re-enters us with busy set: goes to the BIOS */
    cur_bank = unit;
}

/* Copy n bytes between line_buf-like memory and the framebuffer at off;
   op 0 = read, 1 = write, 2 = xor into the screen */
void vram_io(unsigned long off, unsigned char* buf, unsigned n, int op) {
    while (n) {
        unsigned unit = (unsigned)(off / gran);
        unsigned woff = (unsigned)(off - (unsigned long)unit * gran);
        unsigned long room = 65536L - woff;
        unsigned chunk = (room < n) ? (unsigned)room : n;
        unsigned char far* p = (unsigned char far*)MK_FP(win_seg, woff);
        unsigned i;
        set_bank(unit);
        if (op == 1) _fmemcpy(p, buf, chunk);
        else if (op == 0) _fmemcpy(buf, p, chunk);
        else for (i = 0; i < chunk; i++) p[i] ^= buf[i];
        off += chunk; buf += chunk; n -= chunk;
    }
}

unsigned long pix_off(unsigned x, unsigned y) {
    return (unsigned long)y * pitch + (unsigned long)x * bypp;
}

void put_px(unsigned char* p, unsigned long c) {
    p[0] = (unsigned char)c;
    p[1] = (unsigned char)(c >> 8);
    if (bypp > 2) p[2] = (unsigned char)(c >> 16);
    if (bypp > 3) p[3] = 0;
}

void fill_buf(unsigned pixels, unsigned long c) {
    unsigned i;
    for (i = 0; i < pixels; i++) put_px(line_buf + i * bypp, c);
}

/* --- Text drawing --- */
unsigned char far* glyph(unsigned char ch) {
    if (font_type == FONT_8X8) return (ch < 128) ? font + ch * 8 : font_hi + (ch - 128) * 8;
    if (font_type == FONT_9X16 && alt9) {
        unsigned char far* a = alt9;
        while (*a) {
            if (*a == ch) return a + 1;
            a += 17;
        }
    }
    return font + ch * 16;
}

void draw_char(unsigned col, unsigned row, unsigned char ch, unsigned char attr) {
    unsigned char far* g = glyph(ch);
    unsigned long fg = pal[attr & 15], bg = pal[(attr >> 4) & 15];
    int line_char = (cell_w == 9 && ch >= 0xC0 && ch <= 0xDF);  /* box drawing: extend into the 9th dot */
    unsigned y, x;
    if (col >= cols || row >= rows) return;
    for (y = 0; y < cell_h; y++) {
        unsigned char bits = g[y];
        for (x = 0; x < 8; x++) put_px(line_buf + x * bypp, (bits & (0x80 >> x)) ? fg : bg);
        if (cell_w == 9) put_px(line_buf + 8 * bypp, (line_char && (bits & 1)) ? fg : bg);
        vram_io(pix_off(col * cell_w, row * cell_h + y), line_buf, cell_w * bypp, 1);
    }
}

void fill_cells(unsigned top, unsigned left, unsigned bottom, unsigned right, unsigned char attr) {
    unsigned y, w = (right - left + 1) * cell_w;
    fill_buf(w, pal[(attr >> 4) & 15]);
    for (y = top * cell_h; y < (bottom + 1) * cell_h; y++) vram_io(pix_off(left * cell_w, y), line_buf, w * bypp, 1);
}

/* Scroll a window up (dir 1) or down (dir 0) by n lines; n 0 = clear it */
void scroll(int up, unsigned n, unsigned char attr, unsigned top, unsigned left, unsigned bottom, unsigned right) {
    unsigned h, y, bytes;
    if (right >= cols) right = cols - 1;
    if (bottom >= rows) bottom = rows - 1;
    if (top > bottom || left > right) return;
    h = bottom - top + 1;
    if (n == 0 || n >= h) { fill_cells(top, left, bottom, right, attr); return; }
    bytes = (right - left + 1) * cell_w * bypp;
    if (up) {
        for (y = top * cell_h; y < (bottom + 1 - n) * cell_h; y++) {
            vram_io(pix_off(left * cell_w, y + n * cell_h), line_buf, bytes, 0);
            vram_io(pix_off(left * cell_w, y), line_buf, bytes, 1);
        }
        fill_cells(bottom + 1 - n, left, bottom, right, attr);
    } else {
        for (y = (bottom + 1) * cell_h; y-- > (top + n) * cell_h; ) {
            vram_io(pix_off(left * cell_w, y - n * cell_h), line_buf, bytes, 0);
            vram_io(pix_off(left * cell_w, y), line_buf, bytes, 1);
        }
        fill_cells(top, left, top + n - 1, right, attr);
    }
}

/* Underline cursor, drawn with XOR so drawing it twice removes it */
void cursor_xor(void) {
    unsigned col = cursor_pos & 0xFF, row = cursor_pos >> 8, y;
    if (col >= cols || row >= rows) return;
    fill_buf(cell_w, pal[7]);
    for (y = cell_h - 2; y < cell_h; y++) vram_io(pix_off(col * cell_w, row * cell_h + y), line_buf, cell_w * bypp, 2);
}

void cursor_hide(void) { if (cursor_shown) { cursor_xor(); cursor_shown = 0; } }
void cursor_show(void) { cursor_pos = BDA_CURSOR; cursor_xor(); cursor_shown = 1; }

void teletype(unsigned char ch, unsigned char attr) {
    unsigned pos = BDA_CURSOR;
    unsigned x = pos & 0xFF, y = pos >> 8;
    switch (ch) {
    case 7: return;
    case 8: if (x) x--; break;
    case 10: y++; break;
    case 13: x = 0; break;
    default:
        draw_char(x, y, ch, attr);
        if (++x >= cols) { x = 0; y++; }
    }
    if (y >= rows) {
        scroll(1, 1, 0x07, 0, 0, rows - 1, cols - 1);
        y = rows - 1;
    }
    BDA_CURSOR = (y << 8) | x;
}

/* AH=13h: string at ES:BP, CX long, at DH,DL; AL bit 0 = move cursor, bit 1 = char/attr pairs */
void write_string(void) {
    unsigned char far* s = (unsigned char far*)MK_FP(g_es, g_bp);
    unsigned char mode = (unsigned char)g_ax, attr = (unsigned char)g_bx;
    unsigned saved = BDA_CURSOR, n;
    BDA_CURSOR = g_dx;
    for (n = 0; n < g_cx; n++) {
        unsigned char ch = *s++;
        if (mode & 2) attr = *s++;
        teletype(ch, attr);
    }
    if (!(mode & 1)) BDA_CURSOR = saved;
}

/* Runs on our own stack with busy set */
void worker(void) {
    unsigned char ah = g_ax >> 8, al = (unsigned char)g_ax;
    unsigned pos = BDA_CURSOR, i;
    cur_bank = -1;                  /* someone else may have moved the window */
    if (relayout) {                 /* HCTEXT /F changed the font: start a clean screen */
        cursor_shown = 0;
        set_grid();
        fill_cells(0, 0, rows - 1, cols - 1, 0x07);
        pos = 0;
    }
    cursor_hide();
    switch (ah) {
    case 0x02: if ((g_bx >> 8) == 0) BDA_CURSOR = g_dx; break;
    case 0x03: g_dx = pos; g_cx = (cell_h == 8) ? 0x0607 : 0x0E0F; break;
    case 0x06:
    case 0x07:
        scroll(ah == 0x06, al, (unsigned char)(g_bx >> 8), g_cx >> 8, g_cx & 0xFF, g_dx >> 8, g_dx & 0xFF);
        break;
    case 0x08: g_ax = 0x0720; break;
    case 0x09:
    case 0x0A:
        for (i = 0; i < g_cx; i++) {
            unsigned c = (pos & 0xFF) + i;
            draw_char(c % cols, (pos >> 8) + c / cols, al,
                      (ah == 0x09) ? (unsigned char)g_bx : ((g_bx & 15) ? (g_bx & 15) : 7));
        }
        break;
    case 0x0E: teletype(al, (g_bx & 15) ? (g_bx & 15) : 7); break;
    case 0x13: write_string(); break;
    }
    cursor_show();
}

/* Text grid for the screen size and font, published in the BIOS data area */
void set_grid(void) {
    cols = scr_w / cell_w;
    rows = scr_h / cell_h;
    *(unsigned far*)MK_FP(0x40, 0x4A) = cols;
    *(unsigned char far*)MK_FP(0x40, 0x84) = rows - 1;
    *(unsigned far*)MK_FP(0x40, 0x85) = cell_h;
    BDA_CURSOR = 0;
    relayout = 0;
}

/* Is a hi-colour VESA mode on? Set up for it if so */
void check_mode(void) {
    union REGS r;
    struct SREGS s;
    unsigned mode, i;
    unsigned char rs, rp, gs, gp, bs, bp, bpp;

    active = 0;
    cursor_shown = 0;
    r.x.ax = 0x4F03;
    int86(0x10, &r, &r);
    if (r.x.ax != 0x004F) return;
    mode = r.x.bx & 0x3FFF;
    if (mode < 0x100) return;

    segread(&s);
    s.es = s.ds;
    r.x.ax = 0x4F01;
    r.x.cx = mode;
    r.x.di = (unsigned)modeinfo;
    int86x(0x10, &r, &r, &s);
    if (r.x.ax != 0x004F) return;
    if (!(modeinfo[0] & 0x10)) return;          /* text mode */
    if ((modeinfo[2] & 0x07) != 0x07) return;   /* window A must be readable and writable */
    bpp = modeinfo[0x19];
    if (bpp < 15) return;                       /* the BIOS handles text in 4/8-bit modes */

    gran = (unsigned long)*(unsigned*)(modeinfo + 4) * 1024L;
    if (gran == 0) gran = 65536L;
    win_seg = *(unsigned*)(modeinfo + 8);
    pitch = *(unsigned*)(modeinfo + 0x10);
    scr_w = *(unsigned*)(modeinfo + 0x12);
    scr_h = *(unsigned*)(modeinfo + 0x14);
    bypp = (bpp + 7) / 8;
    if (scr_w * bypp > sizeof(line_buf)) return;

    rs = modeinfo[0x1F]; rp = modeinfo[0x20];
    gs = modeinfo[0x21]; gp = modeinfo[0x22];
    bs = modeinfo[0x23]; bp = modeinfo[0x24];
    if (rs == 0) {                              /* VBE 1.x: standard layouts */
        if (bpp == 15) { rs = 5; rp = 10; gs = 5; gp = 5; bs = 5; bp = 0; }
        else if (bpp == 16) { rs = 5; rp = 11; gs = 6; gp = 5; bs = 5; bp = 0; }
        else { rs = 8; rp = 16; gs = 8; gp = 8; bs = 8; bp = 0; }
    }
    for (i = 0; i < 16; i++) {
        pal[i] = ((unsigned long)(rgb16[i][0] >> (8 - rs)) << rp) |
                 ((unsigned long)(rgb16[i][1] >> (8 - gs)) << gp) |
                 ((unsigned long)(rgb16[i][2] >> (8 - bs)) << bp);
    }

    set_grid();
    cur_bank = -1;
    active = 1;
}

/* --- The INT 10h handler --- */
void interrupt int10(unsigned r_bp, unsigned r_di, unsigned r_si, unsigned r_ds, unsigned r_es,
                     unsigned r_dx, unsigned r_cx, unsigned r_bx, unsigned r_ax,
                     unsigned r_ip, unsigned r_cs, unsigned r_fl) {
    unsigned char ah = r_ax >> 8;
    unsigned orig_ax = r_ax, rf;

    if (!busy && active &&
        (ah == 0x02 || ah == 0x03 || ah == 0x06 || ah == 0x07 || ah == 0x08 ||
         ah == 0x09 || ah == 0x0A || ah == 0x0E || ah == 0x13)) {
        busy = 1;
        g_ax = r_ax; g_bx = r_bx; g_cx = r_cx; g_dx = r_dx; g_es = r_es; g_bp = r_bp;
        asm cli
        asm mov word ptr saved_ss, ss
        asm mov word ptr saved_sp, sp
        asm mov ax, ds
        asm mov ss, ax
        asm mov sp, word ptr stack_top
        asm sti
        worker();
        asm cli
        asm mov ss, word ptr saved_ss
        asm mov sp, word ptr saved_sp
        asm sti
        r_ax = g_ax; r_cx = g_cx; r_dx = g_dx;
        busy = 0;
        return;
    }

    /* Pass the call to the BIOS with the caller's registers */
    asm push bp
    asm mov ax, r_ax
    asm mov bx, r_bx
    asm mov cx, r_cx
    asm mov dx, r_dx
    asm mov si, r_si
    asm mov di, r_di
    asm mov es, r_es
    asm push word ptr r_ds
    asm push word ptr r_bp
    asm pop bp
    asm pop ds
    asm pushf
    asm call dword ptr cs:old10
    asm pushf
    asm push bp
    asm push ds
    asm mov bp, sp
    asm mov bp, [bp+6]
    asm mov r_ax, ax
    asm mov r_bx, bx
    asm mov r_cx, cx
    asm mov r_dx, dx
    asm mov r_si, si
    asm mov r_di, di
    asm mov r_es, es
    asm pop word ptr r_ds
    asm pop word ptr r_bp
    asm pop word ptr rf
    asm add sp, 2
    asm push cs
    asm pop ds
    r_fl = (r_fl & ~0x08D5) | (rf & 0x08D5);

    /* After a mode change, see whether we should take over */
    if (!busy && ((orig_ax >> 8) == 0x00 || orig_ax == 0x4F02)) {
        busy = 1;
        asm cli
        asm mov word ptr saved_ss, ss
        asm mov word ptr saved_sp, sp
        asm mov ax, ds
        asm mov ss, ax
        asm mov sp, word ptr stack_top
        asm sti
        check_mode();
        asm cli
        asm mov ss, word ptr saved_ss
        asm mov sp, word ptr saved_sp
        asm sti
        busy = 0;
    }
}

/* --- Install / unload / font (not needed once resident, but stays with it) --- */
static const char* font_names[3] = {"8x8", "8x16", "9x16"};
char cfg_path[80];

void usage(void) {
    printf("HCTEXT v" VERSION " - DOS text in VESA hi-colour modes\n\n");
    printf("  HCTEXT           load (stays resident)\n");
    printf("  HCTEXT /F:9x16   set the font: 8x8, 8x16 or 9x16 (saved in HCTEXT.CFG)\n");
    printf("  HCTEXT /U        unload\n\n");
    printf("Then set a 15/16/24/32-bit VESA mode, e.g.  RESCHANG 111\n");
}

int parse_font(const char* s) {
    int i;
    for (i = 0; i < 3; i++) if (!stricmp(s, font_names[i])) return i;
    return -1;
}

/* HCTEXT.CFG lives next to HCTEXT.EXE: one line, FONT=8x16 */
void set_cfg_path(const char* exe) {
    char* slash;
    strcpy(cfg_path, "HCTEXT.CFG");
    if (!exe || strlen(exe) > sizeof(cfg_path) - 12) return;
    strcpy(cfg_path, exe);
    slash = strrchr(cfg_path, '\\');
    strcpy(slash ? slash + 1 : cfg_path, "HCTEXT.CFG");
}

/* Plain DOS file calls: stdio would need heap buffers, and the heap is kept tiny */
int load_cfg(void) {
    char buf[200], *p, *line;
    unsigned h, n;
    int type = FONT_8X16;
    if (_dos_open(cfg_path, 0, &h)) return -1;
    if (_dos_read(h, buf, sizeof(buf) - 1, &n)) n = 0;
    _dos_close(h);
    buf[n] = 0;
    for (line = buf; *line; line = p) {
        char* eq;
        p = line + strcspn(line, "\r\n");
        if (*p) *p++ = 0;
        while (*p == '\r' || *p == '\n') p++;
        eq = strchr(line, '=');
        if (!eq || *line == ';') continue;
        *eq++ = 0;
        eq[strcspn(eq, " \t")] = 0;
        if (!stricmp(line, "FONT")) {
            int t = parse_font(eq);
            if (t >= 0) type = t;
            else printf("HCTEXT.CFG: unknown font '%s', using 8x16.\n", eq);
        }
    }
    return type;
}

void save_cfg(int type) {
    char buf[100];
    unsigned h, n;
    sprintf(buf, "; HCTEXT settings. FONT can be 8x8, 8x16 or 9x16\r\nFONT=%s\r\n", font_names[type]);
    if (_dos_creat(cfg_path, 0, &h)) { printf("Can't write %s.\n", cfg_path); return; }
    _dos_write(h, buf, strlen(buf), &n);
    _dos_close(h);
}

unsigned char far* rom_font(unsigned bh) {
    struct REGPACK rp;
    rp.r_ax = 0x1130;
    rp.r_bx = bh << 8;
    intr(0x10, &rp);
    return (unsigned char far*)MK_FP(rp.r_es, rp.r_bp);
}

/* Fill in the font variables of the copy at segment seg (ours or the resident one) */
#define AT(seg, var, type) (*(type far*)MK_FP(seg, (unsigned)&(var)))
void apply_font(unsigned seg, int type) {
    AT(seg, font_type, unsigned char) = type;
    AT(seg, cell_w, unsigned) = (type == FONT_9X16) ? 9 : 8;
    AT(seg, cell_h, unsigned) = (type == FONT_8X8) ? 8 : 16;
    if (type == FONT_8X8) {
        AT(seg, font, unsigned char far*) = rom_font(3);
        AT(seg, font_hi, unsigned char far*) = rom_font(4);
    } else {
        AT(seg, font, unsigned char far*) = rom_font(6);
        AT(seg, alt9, unsigned char far*) = rom_font(7);
    }
}

int main(int argc, char* argv[]) {
    void interrupt (*cur)(void) = getvect(0x10);
    unsigned rseg = FP_SEG(cur);
    char far* their_sig = (char far*)MK_FP(rseg, (unsigned)signature);
    int installed = (_fstrcmp(their_sig, (char far*)signature) == 0);
    int type, new_type = -1;

    set_cfg_path(argc > 0 ? argv[0] : NULL);

    if (argc > 1 && (argv[1][1] == 'u' || argv[1][1] == 'U')) {
        if (!installed) { printf("HCTEXT is not loaded.\n"); return 1; }
        if (FP_OFF(cur) != FP_OFF(int10)) {
            printf("HCTEXT can't unload: another program hooked INT 10h after it.\n");
            return 1;
        }
        setvect(0x10, AT(rseg, old10, vecptr));
        _dos_freemem(AT(rseg, my_psp, unsigned));
        printf("HCTEXT unloaded.\n");
        return 0;
    }
    if (argc > 1 && (argv[1][1] == 'f' || argv[1][1] == 'F') && argv[1][2] == ':') {
        new_type = parse_font(argv[1] + 3);
        if (new_type < 0) { printf("Unknown font '%s'.\n\n", argv[1] + 3); usage(); return 1; }
        save_cfg(new_type);
    } else if (argc > 1) { usage(); return 0; }

    if (installed) {
        if (new_type < 0) { printf("HCTEXT is already loaded (HCTEXT /U unloads it).\n"); return 1; }
        apply_font(rseg, new_type);
        if (AT(rseg, active, unsigned char)) AT(rseg, relayout, unsigned char) = 1;
        printf("HCTEXT font is now %s.\n", font_names[new_type]);
        return 0;
    }

    type = (new_type >= 0) ? new_type : load_cfg();
    if (type < 0) {                     /* first run: write the default settings */
        type = FONT_8X16;
        save_cfg(type);
    }
    apply_font(_DS, type);

    my_psp = _psp;
    stack_top = (unsigned)(own_stack + OWN_STACK);
    old10 = getvect(0x10);
    setvect(0x10, int10);
    check_mode();

    printf("HCTEXT v" VERSION " loaded, %s font. Text now works in VESA hi-colour modes.\n",
           font_names[type]);
    fflush(stdout);                     /* keep() exits without flushing */
    _dos_freemem(*(unsigned far*)MK_FP(_psp, 0x2C));    /* environment */
    keep(0, (_DS - _psp) + (_SP >> 4) + 1);
    return 0;
}