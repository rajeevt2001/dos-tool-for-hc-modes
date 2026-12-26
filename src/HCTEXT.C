/*
 * HCTEXT - DOS text output in VESA hi-colour graphics modes (TSR)
 *
 * When a 15/16/24/32-bit VESA mode is active, HCTEXT takes over the
 * video BIOS text functions (INT 10h AH=02,03,06,07,08,09,0A,0E,13) and
 * draws characters with a VGA ROM font (8x8, 8x16 or 9x16, set in
 * HCTEXT.CFG) and 16 colours of your choice (a theme or your own) straight into the banked framebuffer. In every other mode it just passes calls to the BIOS.
 *
 * Copyright (c) 2026 rajeevt2001 - MIT License (see LICENSE)
 * Written by rajeevt2001 with Claude (Anthropic's AI assistant)
 * Build: Turbo C++ 3.0, tiny model:  tcc -mt hctext.c
 */
#include <dos.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define VERSION "1.3"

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
/* The colours of every cell, as text modes keep them in video memory. Text printed without a
   colour of its own takes the cell's colours (a program's coloured window stays coloured).
   Bigger grids than this work too; cells past the end count as light grey. */
#define ATTR_MAX 8192
unsigned char attrs[ATTR_MAX];
unsigned cursor_pos;

/* The palette: hi-colour modes have none of their own, so it is kept here and used for drawing */
unsigned char rgb[16][3];           /* the 16 colours, 0-255 */
unsigned char rgb_size[3], rgb_pos[3];  /* bits and position of R, G, B in a pixel of this mode */
unsigned long old_pal[16];          /* the colours on the screen before a palette change */
#define PAL_FRESH 1                 /* new mode: its black screen must become colour 0 */
#define PAL_NEW   2                 /* HCTEXT /P or /C put new colours in rgb */
unsigned char pal_change = 0;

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

unsigned char cell_attr(unsigned col, unsigned row) {
    unsigned i = row * cols + col;
    return (col < cols && row < rows && i < ATTR_MAX) ? attrs[i] : 0x07;
}

void set_attrs(unsigned row, unsigned left, unsigned right, unsigned char attr) {
    unsigned i = row * cols + left, end = row * cols + right;
    for (; i <= end && i < ATTR_MAX; i++) attrs[i] = attr;
}

/* Colour for AH=0Ah / 0Eh: BL 0 or 7 (what DOS sends) = as the cell is; else BL on its background */
unsigned char text_attr(unsigned col, unsigned row, unsigned char bl) {
    unsigned char old = cell_attr(col, row);
    bl &= 15;
    return (bl == 0 || bl == 7) ? old : (old & 0xF0) | bl;
}

void draw_char(unsigned col, unsigned row, unsigned char ch, unsigned char attr) {
    unsigned char far* g = glyph(ch);
    unsigned long fg = pal[attr & 15], bg = pal[(attr >> 4) & 15];
    int line_char = (cell_w == 9 && ch >= 0xC0 && ch <= 0xDF);  /* box drawing: extend into the 9th dot */
    unsigned y, x;
    if (col >= cols || row >= rows) return;
    set_attrs(row, col, col, attr);
    for (y = 0; y < cell_h; y++) {
        unsigned char bits = g[y];
        for (x = 0; x < 8; x++) put_px(line_buf + x * bypp, (bits & (0x80 >> x)) ? fg : bg);
        if (cell_w == 9) put_px(line_buf + 8 * bypp, (line_char && (bits & 1)) ? fg : bg);
        vram_io(pix_off(col * cell_w, row * cell_h + y), line_buf, cell_w * bypp, 1);
    }
}

void fill_cells(unsigned top, unsigned left, unsigned bottom, unsigned right, unsigned char attr) {
    unsigned y, w = (right - left + 1) * cell_w;
    for (y = top; y <= bottom; y++) set_attrs(y, left, right, attr);
    fill_buf(w, pal[(attr >> 4) & 15]);
    for (y = top * cell_h; y < (bottom + 1) * cell_h; y++) vram_io(pix_off(left * cell_w, y), line_buf, w * bypp, 1);
}

/* The colours move with the text: one row, or part of it, from row 'from' to row 'to' */
void move_attrs(unsigned to, unsigned from, unsigned left, unsigned right) {
    unsigned x;
    for (x = left; x <= right; x++) set_attrs(to, x, x, cell_attr(x, from));
}

/* Which character stands in a cell? Its pixels compared with the font (AH=08h) */
unsigned char read_char(unsigned col, unsigned row) {
    static unsigned char bits[16];
    unsigned char want[4];
    unsigned char far* g;
    unsigned char attr = cell_attr(col, row);
    unsigned x, y, c, blank = 1;
    if (col >= cols || row >= rows || (attr >> 4) == (attr & 15)) return ' ';
    put_px(want, pal[attr & 15]);
    for (y = 0; y < cell_h; y++) {
        vram_io(pix_off(col * cell_w, row * cell_h + y), line_buf, 8 * bypp, 0);
        bits[y] = 0;
        for (x = 0; x < 8; x++) {
            unsigned char* p = line_buf + x * bypp;
            if (p[0] == want[0] && p[1] == want[1] && (bypp < 3 || p[2] == want[2])) bits[y] |= 0x80 >> x;
        }
        if (bits[y]) blank = 0;
    }
    if (blank) return ' ';
    for (c = 1; c < 256; c++) {
        g = glyph((unsigned char)c);
        for (y = 0; y < cell_h && g[y] == bits[y]; y++) ;
        if (y == cell_h) return (unsigned char)c;
    }
    return ' ';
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
        for (y = top; y + n <= bottom; y++) move_attrs(y, y + n, left, right);
        for (y = top * cell_h; y < (bottom + 1 - n) * cell_h; y++) {
            vram_io(pix_off(left * cell_w, y + n * cell_h), line_buf, bytes, 0);
            vram_io(pix_off(left * cell_w, y), line_buf, bytes, 1);
        }
        fill_cells(bottom + 1 - n, left, bottom, right, attr);
    } else {
        for (y = bottom; y >= top + n; y--) move_attrs(y, y - n, left, right);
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
        scroll(1, 1, cell_attr(x, rows - 1), 0, 0, rows - 1, cols - 1);   /* as the BIOS does */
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

/* Work out the pixel values of the 16 colours for this mode */
void pack_pal(void) {
    unsigned i, k;
    for (i = 0; i < 16; i++) {
        pal[i] = 0;
        for (k = 0; k < 3; k++) pal[i] |= (unsigned long)(rgb[i][k] >> (8 - rgb_size[k])) << rgb_pos[k];
    }
}

/* Change the text on the screen from the colours in old_pal to those in pal. Each cell's own
   two colours are replaced; other pixels (a picture, say) stay as they are. */
void repaint(void) {
    unsigned x, y, end, col, row;
    for (y = 0; y < scr_h; y++) {
        unsigned char* p = line_buf;
        unsigned char changed = 0;
        row = y / cell_h;
        vram_io(pix_off(0, y), line_buf, scr_w * bypp, 0);
        for (x = 0, col = 0; x < scr_w; col++) {    /* the strip right of the last column counts as 07 */
            unsigned char attr = cell_attr(col, row);
            unsigned long of = old_pal[attr & 15], ob = old_pal[attr >> 4];
            unsigned long nf = pal[attr & 15], nb = pal[attr >> 4];
            unsigned of_lo = (unsigned)of, ob_lo = (unsigned)ob;
            unsigned char of_hi = (unsigned char)(of >> 16), ob_hi = (unsigned char)(ob >> 16);
            end = x + cell_w;
            if (end > scr_w) end = scr_w;
            if (of == nf && ob == nb) { p += (end - x) * bypp; x = end; continue; }
            changed = 1;
            for (; x < end; x++, p += bypp) {
                unsigned lo = *(unsigned*)p;
                if (lo == ob_lo && (bypp < 3 || p[2] == ob_hi)) put_px(p, nb);
                else if (lo == of_lo && (bypp < 3 || p[2] == of_hi)) put_px(p, nf);
            }
        }
        if (changed) vram_io(pix_off(0, y), line_buf, scr_w * bypp, 1);
    }
}

/* Runs on our own stack with busy set */
void worker(void) {
    unsigned char ah = g_ax >> 8, al = (unsigned char)g_ax;
    unsigned pos = BDA_CURSOR, i;
    cur_bank = -1;                  /* someone else may have moved the window */
    if (pal_change == PAL_NEW || (pal_change == PAL_FRESH && ah != 0x02 && ah != 0x03 && ah != 0x08)) {
        if (pal_change == PAL_NEW) {
            if (!relayout) cursor_hide();   /* it was drawn with the old colours */
            memcpy(old_pal, pal, sizeof(pal));
            pack_pal();
        }
        pal_change = 0;
        if (!relayout) repaint();   /* else the screen is cleared below */
    }
    if (relayout) {                 /* HCTEXT /F changed the font: start a clean screen */
        cursor_shown = 0;
        set_grid();
        fill_buf(scr_w, pal[0]);    /* also the strips the text grid does not cover */
        for (i = 0; i < scr_h; i++) vram_io(pix_off(0, i), line_buf, scr_w * bypp, 1);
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
    case 0x08: g_ax = ((unsigned)cell_attr(pos & 0xFF, pos >> 8) << 8) | read_char(pos & 0xFF, pos >> 8); break;
    case 0x09:
    case 0x0A:
        for (i = 0; i < g_cx; i++) {
            unsigned c = (pos & 0xFF) + i;
            draw_char(c % cols, (pos >> 8) + c / cols, al,
                      (ah == 0x09) ? (unsigned char)g_bx : text_attr(c % cols, (pos >> 8) + c / cols, (unsigned char)g_bx));
        }
        break;
    case 0x0E: teletype(al, text_attr(pos & 0xFF, pos >> 8, (unsigned char)g_bx)); break;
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
    memset(attrs, 0x07, ATTR_MAX);
}

/* Is a hi-colour VESA mode on? Set up for it if so */
void check_mode(void) {
    union REGS r;
    struct SREGS s;
    unsigned mode;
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
    rgb_size[0] = rs; rgb_size[1] = gs; rgb_size[2] = bs;
    rgb_pos[0] = rp; rgb_pos[1] = gp; rgb_pos[2] = bp;
    pack_pal();
    memcpy(old_pal, pal, sizeof(pal));
    old_pal[0] = 0;
    pal_change = pal[0] ? PAL_FRESH : 0;    /* done at the first text, graphics programs never see it */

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

/* --- Install / unload / font / palette (not needed once resident, but stays with it) --- */
static const char* font_names[3] = {"8x8", "8x16", "9x16"};
char cfg_path[80];

/* The same themes as PAL.EXE, by the same names */
#define THEMES 15
#define THEME_CUSTOM THEMES
static const char* theme_names[THEMES + 1] = {
    "cga", "campbell", "campbell-ps", "dark+", "dimidium", "ibm-5153", "one-half-dark",
    "one-half-light", "ottosson",
    "solarized-dark", "solarized-light", "tango-dark", "tango-light", "vintage", "inverted", "custom"
};
static const unsigned char themes[THEMES][16][3] = {
    {   /* cga */
        {0,0,0}, {0,0,170}, {0,170,0}, {0,170,170}, {170,0,0}, {170,0,170}, {170,85,0}, {170,170,170},
        {85,85,85}, {85,85,255}, {85,255,85}, {85,255,255}, {255,85,85}, {255,85,255}, {255,255,85}, {255,255,255}
    },
    {   /* campbell */
        {12,12,12}, {0,55,218}, {19,161,14}, {58,150,221}, {197,15,31}, {136,23,152}, {193,156,0}, {204,204,204},
        {118,118,118}, {59,120,255}, {22,198,12}, {97,214,214}, {231,72,86}, {180,0,158}, {249,241,165}, {242,242,242}
    },
    {   /* campbell-ps */
        {1,36,86}, {0,55,218}, {19,161,14}, {58,150,221}, {197,15,31}, {136,23,152}, {193,156,0}, {204,204,204},
        {118,118,118}, {59,120,255}, {22,198,12}, {97,214,214}, {231,72,86}, {180,0,158}, {249,241,165}, {242,242,242}
    },
    {   /* dark+ */
        {0,0,0}, {5,117,216}, {13,188,121}, {17,168,205}, {205,49,49}, {188,63,188}, {229,229,16}, {229,229,229},
        {102,102,102}, {59,142,234}, {35,209,139}, {41,184,219}, {241,76,76}, {214,112,214}, {245,245,67}, {229,229,229}
    },
    {   /* dimidium */
        {0,0,0}, {5,117,216}, {96,180,66}, {29,182,187}, {207,73,76}, {175,94,210}, {219,156,17}, {186,183,182},
        {129,126,126}, {104,141,253}, {55,229,123}, {50,224,251}, {255,100,59}, {237,111,233}, {252,205,26}, {222,227,228}
    },
    {   /* ibm-5153 */
        {0,0,0}, {0,0,170}, {0,170,0}, {0,170,170}, {170,0,0}, {170,0,170}, {196,126,0}, {170,170,170},
        {85,85,85}, {85,85,255}, {85,255,85}, {85,255,255}, {255,85,85}, {255,85,255}, {255,255,85}, {255,255,255}
    },
    {   /* one-half-dark */
        {40,44,52}, {97,175,239}, {152,195,121}, {86,182,194}, {224,108,117}, {198,120,221}, {229,192,123}, {220,223,228},
        {90,99,116}, {97,175,239}, {152,195,121}, {86,182,194}, {224,108,117}, {198,120,221}, {229,192,123}, {220,223,228}
    },
    {   /* one-half-light */
        {255,255,255}, {1,132,188}, {80,161,79}, {9,151,179}, {228,86,73}, {166,38,164}, {193,131,1}, {79,82,93},
        {250,250,250}, {97,175,239}, {152,195,121}, {86,181,193}, {223,108,117}, {197,119,221}, {228,192,122}, {56,58,66}
    },
    {   /* ottosson */
        {0,0,0}, {32,77,190}, {63,174,58}, {0,167,178}, {190,44,33}, {187,85,190}, {190,154,74}, {190,190,190},
        {128,128,128}, {47,106,255}, {88,234,81}, {0,225,240}, {255,62,48}, {252,116,255}, {255,201,68}, {255,255,255}
    },
    {   /* solarized-dark */
        {0,43,54}, {38,139,210}, {133,153,0}, {42,161,152}, {220,50,47}, {211,54,130}, {181,137,0}, {238,232,213},
        {7,54,66}, {131,148,150}, {88,110,117}, {131,148,150}, {203,75,22}, {108,113,196}, {101,123,131}, {253,246,227}
    },
    {   /* solarized-light */
        {253,246,227}, {38,139,210}, {133,153,0}, {42,161,152}, {220,50,47}, {211,54,130}, {181,137,0}, {7,54,66},
        {238,232,213}, {131,148,150}, {88,110,117}, {131,148,150}, {203,75,22}, {108,113,196}, {101,123,131}, {0,43,54}
    },
    {   /* tango-dark */
        {0,0,0}, {52,101,164}, {78,154,6}, {6,152,154}, {204,0,0}, {117,80,123}, {196,160,0}, {211,215,207},
        {85,87,87}, {114,159,207}, {138,226,52}, {52,226,226}, {239,41,41}, {173,127,168}, {252,233,79}, {238,238,236}
    },
    {   /* tango-light */
        {238,238,236}, {52,101,164}, {78,154,6}, {6,152,154}, {204,0,0}, {117,80,123}, {196,160,0}, {85,87,87},
        {211,215,207}, {114,159,207}, {138,226,52}, {52,226,226}, {239,41,41}, {173,127,168}, {252,233,79}, {0,0,0}
    },
    {   /* vintage */
        {0,0,0}, {0,0,128}, {0,128,0}, {0,128,128}, {128,0,0}, {128,0,128}, {128,128,0}, {192,192,192},
        {128,128,128}, {0,0,255}, {0,255,0}, {0,255,255}, {255,0,0}, {255,0,255}, {255,255,0}, {255,255,255}
    },
    {   /* inverted */
        {255,255,255}, {0,0,170}, {0,170,0}, {0,170,170}, {170,0,0}, {170,0,170}, {170,85,0}, {85,85,85},
        {170,170,170}, {85,85,255}, {85,255,85}, {85,255,255}, {255,85,85}, {255,85,255}, {255,255,85}, {0,0,0}
    }
};

/* What HCTEXT.CFG says */
int cfg_font = FONT_8X16, cfg_theme = 0;
unsigned char custom[16][3], have_custom = 0;

void usage(void) {
    int i;
    printf("HCTEXT v" VERSION " - DOS text in VESA hi-colour modes\n\n");
    printf("  HCTEXT           load (stays resident)\n");
    printf("  HCTEXT /F:9x16   set the font: 8x8, 8x16 or 9x16 (saved in HCTEXT.CFG)\n");
    printf("  HCTEXT /P:name   set the 16 colours (saved): a theme, or custom for your own:\n");
    for (i = 0; i <= THEMES; i++) printf("%s%s", (i % 6) ? " " : "\n      ", theme_names[i]);
    printf("\n\n  HCTEXT /C:n,r,g,b  change colour n (0-15) to r,g,b (0-255): makes custom\n"
           "                   from the colours in use, and saves it\n");
    printf("  HCTEXT /U        unload\n\n");
    printf("Then set a 15/16/24/32-bit VESA mode, e.g.  RESCHANG 111\n");
}

int parse_font(const char* s) {
    int i;
    for (i = 0; i < 3; i++) if (!stricmp(s, font_names[i])) return i;
    return -1;
}

int parse_theme(const char* s) {
    int i;
    for (i = 0; i <= THEMES; i++) if (!stricmp(s, theme_names[i])) return i;
    return -1;
}

/* Read count numbers 0-255 with commas between them; 0 = something else is there */
int parse_nums(const char* s, unsigned char* out, int count) {
    while (count--) {
        unsigned v = 0;
        if (*s < '0' || *s > '9') return 0;
        while (*s >= '0' && *s <= '9') {
            v = v * 10 + (*s++ - '0');
            if (v > 255) return 0;
        }
        *out++ = (unsigned char)v;
        if (*s != (count ? ',' : 0)) return 0;
        s++;
    }
    return 1;
}

const unsigned char* theme_rgb(void) {
    if (cfg_theme == THEME_CUSTOM) return have_custom ? custom[0] : themes[0][0];
    return themes[cfg_theme][0];
}

/* HCTEXT.CFG lives next to HCTEXT.EXE: FONT=8x16, PALETTE=name, COLOR0=r,g,b ... COLOR15 */
void set_cfg_path(const char* exe) {
    char* slash;
    strcpy(cfg_path, "HCTEXT.CFG");
    if (!exe || strlen(exe) > sizeof(cfg_path) - 12) return;
    strcpy(cfg_path, exe);
    slash = strrchr(cfg_path, '\\');
    strcpy(slash ? slash + 1 : cfg_path, "HCTEXT.CFG");
}

/* Plain DOS file calls: stdio would need heap buffers, and the heap is kept tiny.
   The text goes through attrs, which is not in use before check_mode. */
#define CFG_BUF ((char*)attrs)

/* 0 = there is no file */
int load_cfg(void) {
    char *buf = CFG_BUF, *p, *line;
    unsigned h, n;
    if (_dos_open(cfg_path, 0, &h)) return 0;
    if (_dos_read(h, buf, ATTR_MAX - 1, &n)) n = 0;
    _dos_close(h);
    buf[n] = 0;
    for (line = buf; *line; line = p) {
        char* eq;
        int t;
        p = line + strcspn(line, "\r\n");
        if (*p) *p++ = 0;
        while (*p == '\r' || *p == '\n') p++;
        eq = strchr(line, '=');
        if (!eq || *line == ';') continue;
        *eq++ = 0;
        eq[strcspn(eq, " \t")] = 0;
        if (!stricmp(line, "FONT")) {
            t = parse_font(eq);
            if (t >= 0) cfg_font = t;
            else printf("HCTEXT.CFG: unknown font '%s', using 8x16.\n", eq);
        } else if (!stricmp(line, "PALETTE")) {
            t = parse_theme(eq);
            if (t >= 0) cfg_theme = t;
            else printf("HCTEXT.CFG: unknown palette '%s', using cga.\n", eq);
        } else if (!strnicmp(line, "COLOR", 5)) {
            t = atoi(line + 5);
            if (!have_custom) { memcpy(custom, themes[0], sizeof(custom)); have_custom = 1; }
            if (line[5] < '0' || line[5] > '9' || t > 15 || !parse_nums(eq, custom[t], 3))
                printf("HCTEXT.CFG: %s must be COLOR0 to COLOR15 = r,g,b (0-255).\n", line);
        }
    }
    return 1;
}

void save_cfg(void) {
    char* buf = CFG_BUF;
    unsigned h, n;
    int i, len, bad;
    len = sprintf(buf, "; HCTEXT settings. FONT can be 8x8, 8x16 or 9x16\r\nFONT=%s\r\n"
                  "; PALETTE is a theme (HCTEXT /? lists them) or custom\r\nPALETTE=%s\r\n",
                  font_names[cfg_font], theme_names[cfg_theme]);
    if (have_custom) {
        len += sprintf(buf + len, "; The custom palette: red,green,blue, 0 to 255\r\n");
        for (i = 0; i < 16; i++)
            len += sprintf(buf + len, "COLOR%d=%d,%d,%d\r\n", i, custom[i][0], custom[i][1], custom[i][2]);
    }
    if (_dos_creat(cfg_path, 0, &h)) { printf("Can't write %s.\n", cfg_path); return; }
    bad = _dos_write(h, buf, len, &n);
    _dos_close(h);
    if (bad || n != len) printf("Can't write %s.\n", cfg_path);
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
    int i, had_cfg, new_font = 0, new_pal = 0;
    unsigned char num[4];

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
    had_cfg = load_cfg();
    for (i = 1; i < argc; i++) {
        char* a = argv[i];
        char opt = (*a == '/' || *a == '-') ? a[1] | 0x20 : 0;
        int t;
        if (opt == 0 || a[2] != ':') { usage(); return 0; }
        a += 3;
        if (opt == 'f') {
            t = parse_font(a);
            if (t < 0) { printf("Unknown font '%s'.\n\n", a); usage(); return 1; }
            cfg_font = t;
            new_font = 1;
        } else if (opt == 'p') {
            t = parse_theme(a);
            if (t < 0) { printf("Unknown palette '%s'.\n\n", a); usage(); return 1; }
            if (t == THEME_CUSTOM && !have_custom) {
                printf("There is no custom palette yet. HCTEXT /C:n,r,g,b makes one.\n");
                return 1;
            }
            cfg_theme = t;
            new_pal = 1;
        } else if (opt == 'c') {
            if (!parse_nums(a, num, 4) || num[0] > 15) {
                printf("Use /C:n,r,g,b with n 0-15 and r,g,b 0-255, e.g. /C:7,255,176,0\n");
                return 1;
            }
            memmove(custom, theme_rgb(), sizeof(custom));
            memcpy(custom[num[0]], num + 1, 3);
            have_custom = 1;
            cfg_theme = THEME_CUSTOM;
            new_pal = 1;
        } else { usage(); return 0; }
    }
    if (new_font || new_pal || (!had_cfg && !installed)) save_cfg();    /* first run: the defaults */

    if (installed) {
        if (!new_font && !new_pal) { printf("HCTEXT is already loaded (HCTEXT /U unloads it).\n"); return 1; }
        if (new_pal) {
            _fmemcpy(MK_FP(rseg, (unsigned)rgb), theme_rgb(), sizeof(rgb));
            if (AT(rseg, active, unsigned char)) AT(rseg, pal_change, unsigned char) = PAL_NEW;
        }
        if (new_font) {
            apply_font(rseg, cfg_font);
            if (AT(rseg, active, unsigned char)) AT(rseg, relayout, unsigned char) = 1;
        }
        _AH = 0x03; _BH = 0;
        geninterrupt(0x10);             /* any text call makes the resident copy act on it now */
        if (new_font) printf("HCTEXT font is now %s.\n", font_names[cfg_font]);
        if (new_pal) printf("HCTEXT palette is now %s.\n", theme_names[cfg_theme]);
        return 0;
    }

    apply_font(_DS, cfg_font);
    memcpy(rgb, theme_rgb(), sizeof(rgb));

    my_psp = _psp;
    stack_top = (unsigned)(own_stack + OWN_STACK);
    old10 = getvect(0x10);
    setvect(0x10, int10);
    check_mode();

    printf("HCTEXT v" VERSION " loaded, %s font, %s palette.\nText now works in VESA hi-colour modes.\n",
           font_names[cfg_font], theme_names[cfg_theme]);
    fflush(stdout);                     /* keep() exits without flushing */
    _dos_freemem(*(unsigned far*)MK_FP(_psp, 0x2C));    /* environment */
    keep(0, (_DS - _psp) + (_SP >> 4) + 1);
    return 0;
}