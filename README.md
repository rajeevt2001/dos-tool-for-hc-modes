# HCTEXT

A small DOS TSR that makes text work in VESA **hi-colour** graphics modes
(15-, 16-, 24- and 32-bit colour).

Normally, when you switch DOS into a mode like 640x480 with 65,536 colours,
the video BIOS can't draw text there: the `C:\>` prompt, `DIR` output and
error messages all go nowhere and the screen looks frozen. HCTEXT fixes that.
It takes over the BIOS text functions and draws each character itself, using
the VGA ROM 8x16 font, straight into the graphics framebuffer.

It's a companion to [DOS Resolution Changer](https://github.com/rajeevt2001/Dos-Resolution-Changer).

## Screenshots

The real DOS prompt (`ECHO`, `VER`, `DIR /W`) running in hi-colour modes:

| | |
| --- | --- |
| ![1024x768 16-bit](Screenshots/mode117.png) | ![800x600 32-bit](Screenshots/mode115.png) |
| 1024x768, 65K colours (mode 117h): 128x48 text | 800x600, 16M colours (mode 115h): 100x37 text |
| ![640x480 32-bit](Screenshots/mode112.png) | ![320x200 16-bit](Screenshots/mode10E.png) |
| 640x480, 16M colours (mode 112h): 80x30 text | 320x200, 65K colours (mode 10Eh): 40x12 text |

## Usage

```
HCTEXT          load it (stays in memory, about 11 KB)
RESCHANG 111    switch to 640x480, 65K colours (or any hi-colour VESA mode)
DIR             ...and the prompt just works
RESCHANG 3      back to normal text mode
HCTEXT /U       unload it
```

Any program that sets the mode works, not only RESCHANG. HCTEXT notices
every mode change and only takes over while a 15/16/24/32-bit VESA mode is
on. In all other modes it passes everything straight to the BIOS.

## What it supports

- Teletype output (everything DOS prints), with scrolling at the bottom
- Cursor position (an underline cursor is drawn at the current position)
- Write character / attribute (16 text colours, foreground and background)
- Scroll window up/down and clear screen (`CLS`)
- Write string (INT 10h AH=13h)
- Text grid of width/8 x height/16 (80x30 in 640x480, 100x37 in 800x600, ...)
- Correct colours in any pixel layout the VESA BIOS reports (5:5:5, 5:6:5, 8:8:8)

## Limits

- Programs that write directly to text memory (segment B800), such as EDIT,
  Norton Commander or full-screen menus, won't show up. HCTEXT only helps
  programs that print through DOS or the video BIOS.
- Drawing pixels is slower than real text mode. On a Pentium it feels normal;
  on a 486 it's noticeably slower when scrolling.
- Needs a VESA BIOS with a readable and writable window A (nearly all cards).

## Building

Turbo C++ 3.0, tiny memory model:

```
tcc -mt hctext.c
```

`src/HCTEST.C` is the test program used during development. `HCTEST 111`
sets mode 111h, prints test text and saves the framebuffer to `FB.BIN`.
`HCTEST d` saves whatever is on screen now.

## Tested on

- DOSBox-X (S3 Trio64 emulation, 2 MB): modes 10Eh, 110h, 111h, 112h,
  114h, 115h and 117h (320x200 up to 1024x768, 15/16/32-bit)
- Real-hardware testing is in progress

## Credits

- **rajeevt2001**: idea, design, testing
- **Claude** (AI assistant by Anthropic): code, written together with rajeevt2001

## License

MIT - see [LICENSE](LICENSE).
