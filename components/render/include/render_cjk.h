/*
 * render_cjk.h -- 16x16 1-bit CJK glyph table generated from the UI strings.
 *
 * The table is sorted by code point so the renderer can binary-search it.
 * render_cjk_lookup() in render.c is the only consumer.
 */
#ifndef RENDER_CJK_H
#define RENDER_CJK_H

#include <stddef.h>
#include <stdint.h>

#define RENDER_CJK_WIDTH 16
#define RENDER_CJK_HEIGHT 16
#define RENDER_CJK_BYTES 32

extern const uint16_t render_cjk_codepoints[];
extern const uint8_t render_cjk_bitmaps[][RENDER_CJK_BYTES];
extern const size_t render_cjk_count;

#endif /* RENDER_CJK_H */
