// Assets.car (compiled asset catalog) reader: a C port of the ios-browser-lab's assetscar/reader (bom.mjs, car.mjs,
// deepmap.mjs, select.mjs) and of its host adapter (abi/host-additions/assets-car.mjs), with the same answers. LZFSE and
// LZVN come from Apple's open-source lzfse (BSD-3-Clause, fetched by tools/fetch-lzfse.sh).
#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct car car;

// NULL when the bytes are not a catalog this reads; err gets the reason
car *car_open(const uint8_t *bytes, size_t len, char *err, size_t errlen);
void car_free(car *c);

// image(name, scale, dark): 1 and out = [group id, pixel width, pixel height, scale, template (0 none, 1 template, 2 original),
// cap insets top, leading, bottom, trailing (points), resizing (-1 none, 0 stretch, 1 tile)]; 0: no such image
int car_image(car *c, const char *name, size_t nl, double scale, int dark, double out[10]);
// a color set in extended sRGB for the appearance and gamut (srgb_gamut: the sRGB variant, else Display P3's); returns the
// component count written (4, or what an unconverted colour space has), 0: no such color
int car_color(car *c, const char *name, size_t nl, int dark, int srgb_gamut, double out[4]);
// a data set (NSDataAsset): its bytes (owned by the catalog) and UTI; -1: none
long car_data(car *c, const char *name, size_t nl, const uint8_t **bytes, const char **uti);
// the pixels of group `id`: premultiplied RGBA rows as decoded (owned by the catalog);
// NULL with err set when the rendition cannot be decoded
const uint8_t *car_bitmap(car *c, int id, int *w, int *h, char *err, size_t errlen);
// the file of a JPEG rendition of group `id` (decoded on the app's side), NULL when it is not one
const uint8_t *car_encoded(car *c, int id, size_t *len);
// why image() answers nothing or its pixels do not decode: the reason's length (written cut to cap), 0: there is none
size_t car_why(car *c, const char *name, size_t nl, double scale, int dark, char *buf, size_t cap);
// reports (a colour space not converted, a rendition not decoded) go here; default: the console
void car_set_report(void (*report)(const char *msg));
// The embedder's HEIF (HEVC) decoder, for renditions stored as HEIF images: the file's pixels as straight RGBA8 rows
// (malloc'd; the reader takes them), NULL with why set when it cannot decode them. None set (the CLI): such images fail
// by name when drawn, as the lab's page does without an HEVC decoder.
typedef uint8_t *(*car_heif_decoder)(const uint8_t *file, size_t len, int *width, int *height, char *why, size_t whylen);
void car_set_heif_decoder(car_heif_decoder d);
// A custom symbol of the catalog (an Xcode .symbolset: a vector-glyph rendition), as the lab's uikit/host-additions/
// symbol-glyph.mjs answers it: the number of values of its glyph (metrics, viewBox and outline; up to cap of them written
// at out), 0 when there is no symbol of that name, -1 when there is one this cannot read (why says why)
long car_symbol_glyph(car *c, const char *name, size_t nl, int weight, int size, double *out, long cap, char *why, size_t whylen);
// the catalog's asset names, in its own order (for tools)
int car_name_count(car *c);
const char *car_name_at(car *c, int i);
