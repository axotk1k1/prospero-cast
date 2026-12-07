/* Anti-aliased SDF renderer for ProsperoCast HUD glass chrome and vector icons.
 * Writes uncompressed PNG files into /data/ps5-stream/ for Sce.PlayStation.PUI.UI2.ImageBox.
 * Copyright (C) 2026 ProsperoCast. GPL-3.0-or-later. */
#ifndef HUD_GFX_H
#define HUD_GFX_H

/* Generates all HUD PNG assets into dir (e.g. "/data/ps5-stream"). Returns 0 on success. */
int hud_gfx_generate(const char *dir);

#endif
