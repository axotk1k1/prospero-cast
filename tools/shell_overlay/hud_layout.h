/* HUD geometry shared by the picture generator and the blob. Positions are written in the
 * pixels of dump_work/overlay_mockup.jpg (2576x1449) and turned into 1920x1080 screen pixels
 * at three quarters of the mockup's size. Constant expressions only: no code, no data.
 * Copyright (C) 2026 ProsperoCast. GPL-3.0-or-later. */
#ifndef HUD_LAYOUT_H
#define HUD_LAYOUT_H
#include "hud_metrics.h"

#define HUD_K 0.56f
#define HX(mx) ((int)(960.5f + ((float)(mx) - 1319.0f) * HUD_K))
#define HY(my) ((int)(540.5f + ((float)(my) - 816.0f) * HUD_K))
#define HS(mw) ((int)(0.5f + (float)(mw) * HUD_K))

/* The picture holding everything that never changes. */
#define BG_X HX(222)
#define BG_Y HY(262)
#define BG_W (HX(2416) - BG_X)
#define BG_H (HY(1340) - BG_Y)

/* Top bar */
#define TOP_X HX(262)
#define TOP_Y HY(303)
#define TOP_W (HX(1440) - TOP_X)
#define TOP_H HS(116)
#define TOP_MID HY(361)
#define TOP_DIV1 HX(788)
#define TOP_DIV2 HX(1088)
#define BRAND_X HX(432)
#define STATUS_DOT_X HX(842)
#define STATUS_X HX(890)
#define FORMAT_X HX(1124)

/* The deck of six tiles; the timer and the bar below share its edges. */
#define DECK_X HX(262)
#define DECK_Y HY(478)
#define DECK_RIGHT HX(2376)
#define DECK_W (DECK_RIGHT - DECK_X)
#define DECK_H (HY(841) - DECK_Y)

#define TIMER_W HS(312)
#define TIMER_X (DECK_RIGHT - TIMER_W)
#define TIMER_ICON_X (TIMER_X + HS(60))
#define TIMER_TEXT_X (TIMER_X + HS(106))

#define TILE_X(i) HX(310 + (i) * 344)
#define TILE_Y HY(530)
#define TILE_W HS(298)
#define TILE_H HS(259)
#define TILE_GLOW 10
#define ICON_SIZE 48
#define TILE_ICON_Y (HY(609) - ICON_SIZE / 2)
#define TILE_ONE_LINE HY(704)
#define TILE_LINE_1 HY(692)
#define TILE_LINE_2 HY(737)

/* Status bar: four sections */
#define BAR_Y HY(866)
#define BAR_H (HY(1034) - BAR_Y)
#define BAR_MID HY(950)
#define BAR_DIV1 HX(850)
#define BAR_DIV2 HX(1318)
#define BAR_DIV3 HX(1844)
#define YT_ICON_X HX(330)
#define YT_TEXT_X HX(456)
#define SIGNAL_X HX(920)
#define RATE_X HX(1014)
#define RATE_MID HY(922)
#define DROPS_MID HY(982)
#define VIDEO_ICON_X HX(1392)
#define VIDEO_TEXT_X HX(1510)
#define AUDIO_ICON_X HX(1910)
#define AUDIO_TEXT_X HX(2030)
#define DOT_SIZE 14
#define DOT_GAP 11
#define VIDEO_DOT_X (VIDEO_TEXT_X + HUD_W_VP9_RING + DOT_GAP)
#define AUDIO_DOT_X (AUDIO_TEXT_X + HUD_W_OPUS + DOT_GAP)

/* Confirmation / answer banner */
#define BANNER_Y HY(1068)
#define BANNER_H (HY(1148) - BANNER_Y)

/* Hints capsule: X Select | O Back | Hold ... (2s), centred under the bar. */
#define HINT_PAD 26
#define HINT_ICON 22
#define HINT_GAP 9
#define HINT_SEP 20
#define HINT_W (2 * HINT_PAD + 2 * (HINT_ICON + HINT_GAP) + HUD_W_SELECT + HUD_W_BACK + 4 * HINT_SEP + 2 + \
                HUD_W_HOLD_LONGEST)
#define HINT_X (DECK_X + (DECK_W - HINT_W) / 2)
#define HINT_Y HY(1192)
#define HINT_H HS(96)
#define HINT_TEXT_X (HINT_X + HINT_W - HINT_PAD - HUD_W_HOLD_LONGEST)

/* Link / QR and Telemetry cover the deck and the bar. */
#define SUB_Y DECK_Y
#define SUB_H (HY(1034) - DECK_Y)
#define SUB_TEXT_X (DECK_X + 32)
#define SUB_TEXT_W (DECK_W - 64)
#define SUB_TITLE_Y (SUB_Y + 20)
#define SUB_LINE_Y(i) (SUB_Y + 74 + (i) * 36)
#define SUB_LINES 6
#endif
