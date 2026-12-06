// Album art: the embedded picture of a track (ID3 APIC, MP4 covr, FLAC picture block) or a
// cover.jpg / folder.png / front.jpeg next to it, decoded with FFmpeg into XRGB pixels.
#pragma once
#include <stdint.h>

// Fits the picture into w x h (aspect kept, black bars). Returns 1 if a picture was decoded.
int cover_load(const char *path, uint32_t *dst, int w, int h);