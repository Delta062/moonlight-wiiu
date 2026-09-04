/*
 * This file is part of Moonlight Embedded.
 *
 * Copyright (C) 2015-2019 Iwan Timmer
 *
 * Moonlight is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 *
 * Moonlight is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with Moonlight; if not, see <http://www.gnu.org/licenses/>.
 */

#include "connection.h"
#include "config.h"

#include <Limelight.h>

#include <SDL2/SDL.h>

#include <client.h>
#include <errors.h>

#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <string.h>
#include <unistd.h>
#include <limits.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netdb.h>
#include <arpa/inet.h>

#include "wiiu/wiiu.h"
#include "wiiu/keyboard.h"
#include "wiiu/image.h"
#include <whb/gfx.h>
#include <vpad/input.h>
#include <coreinit/time.h>
#include <coreinit/thread.h>
#include <malloc.h>

#ifdef DEBUG
void Debug_Init();
#endif

int state = STATE_INVALID;

// Draws a horizontal divider from x out to the right margin, at
// whatever font size is currently set -- built by measuring the
// actual glyph width and repeating it just enough times to fit,
// rather than a fixed character count. A fixed-length string only
// ever looks right at the one font size/canvas width it was tuned
// for; this is what silently broke (running most of the way off the
// right edge on every screen) when the canvas shrank from 1920 to
// 854 wide and nothing caught it, since it's a string literal rather
// than a numeric constant the earlier rescaling pass could find.
static void draw_divider(uint32_t x, uint32_t y) {
  static const char* SEGMENT = "\u2501";
  uint32_t targetWidth = (x < FONT_BUFFER_WIDTH - SCREEN_MARGIN) ? (FONT_BUFFER_WIDTH - SCREEN_MARGIN - x) : 0;
  uint32_t segmentWidth = Font_GetTextWidth(SEGMENT);
  if (segmentWidth == 0) {
    return;
  }

  int count = (int) (targetWidth / segmentWidth);
  if (count < 1) {
    count = 1;
  }
  if (count > 120) {
    count = 120; // guards the buffer below; comfortably more than this screen ever needs
  }

  char bar[120 * 3 + 1];
  bar[0] = '\0';
  for (int i = 0; i < count; i++) {
    strcat(bar, SEGMENT);
  }

  Font_Print(x, y, bar);
}

int is_error = 0;
char message_buffer[1024] = "\0";

int autostream = 0;

int pending_auto_reconnect = 0;
int reconnect_attempts_remaining = AUTO_RECONNECT_MAX_ATTEMPTS;
uint64_t reconnect_deadline_ms = 0;

// --- Settings UI ------------------------------------------------------
//
// A small, data-driven-ish menu over the subset of moonlight.conf options
// that matter most day to day. Deliberately excludes a few things:
//  - `sops`: main() forces config.sops = false unconditionally further
//    down (a pre-existing "// TODO" from upstream), so exposing a toggle
//    for it here would silently do nothing on the next launch. Left
//    alone rather than fighting that override.
//  - `platform`, `codec`, `hdr`, `pin`, `port`, `inputs`, `mapping`:
//    advanced/rarely-touched options that still belong in moonlight.conf.

enum {
  SETTING_RESOLUTION,
  SETTING_FPS,
  SETTING_BITRATE,
  SETTING_PACKETSIZE,
  SETTING_APP,
  SETTING_LOCALAUDIO,
  SETTING_QUITAPPAFTER,
  SETTING_VIEWONLY,
  SETTING_DISABLE_GAMEPAD,
  SETTING_SWAP_AB,
  SETTING_SWAP_XY,
  SETTING_MOUSE_MODE,
  SETTING_ROTATE,
  SETTING_COUNT,
};

typedef struct { int w, h; } res_preset_t;
static const res_preset_t RES_PRESETS[] = {
  {640, 360}, {854, 480}, {1280, 720}, {1920, 1080},
};
#define RES_PRESET_COUNT (sizeof(RES_PRESETS) / sizeof(RES_PRESETS[0]))

static const int FPS_PRESETS[] = {30, 60};
#define FPS_PRESET_COUNT (sizeof(FPS_PRESETS) / sizeof(FPS_PRESETS[0]))

static const int ROTATE_PRESETS[] = {0, 90, 180, 270};
#define ROTATE_PRESET_COUNT (sizeof(ROTATE_PRESETS) / sizeof(ROTATE_PRESETS[0]))

static const char* MOUSE_MODE_LABELS[] = {"Relative", "Absolute", "Touchscreen"};
#define MOUSE_MODE_COUNT (sizeof(MOUSE_MODE_LABELS) / sizeof(MOUSE_MODE_LABELS[0]))

#define BITRATE_STEP_KBPS 500
#define BITRATE_MIN_KBPS 500
#define BITRATE_MAX_KBPS 20000

// Practical, conservative ceilings for the Wii U specifically -- not
// theoretical link speeds. The built-in radio is 2.4GHz b/g/n and is
// widely the weakest link in the whole setup; going much above this
// tends to produce exactly the packet-loss-driven -1/-5 disconnects.
// The official/common third-party USB LAN adapters are 10/100 Fast
// Ethernet (not Gigabit), so even wired has a real ceiling -- just a
// much higher and far more consistent one.
#define WIFI_SAFE_BITRATE_KBPS_MAX 10000
#define WIRED_SAFE_BITRATE_KBPS_MAX 35000

#define PACKETSIZE_STEP 128
#define PACKETSIZE_MIN 512
#define PACKETSIZE_MAX 1500

// Finds the closest matching preset index for a value that may not
// exactly match any preset (e.g. a bitrate set by hand in moonlight.conf).
static int find_closest_int_preset(const int* presets, int count, int value) {
  int best = 0;
  int bestDiff = -1;
  for (int i = 0; i < count; i++) {
    int diff = presets[i] > value ? presets[i] - value : value - presets[i];
    if (bestDiff == -1 || diff < bestDiff) {
      bestDiff = diff;
      best = i;
    }
  }
  return best;
}

static int find_resolution_preset(int width, int height) {
  for (int i = 0; i < (int) RES_PRESET_COUNT; i++) {
    if (RES_PRESETS[i].w == width && RES_PRESETS[i].h == height) {
      return i;
    }
  }
  return 2; // default to 1280x720 if the current value isn't one of ours
}

// Adjusts the setting at `index` by one step in `direction` (-1 or 1).
// Only handles steppable settings; SETTING_APP is handled separately via
// the keyboard.
static void settings_adjust(PCONFIGURATION config, int index, int direction) {
  switch (index) {
    case SETTING_RESOLUTION: {
      int cur = find_resolution_preset(config->stream.width, config->stream.height);
      cur = (cur + direction + RES_PRESET_COUNT) % RES_PRESET_COUNT;
      config->stream.width = RES_PRESETS[cur].w;
      config->stream.height = RES_PRESETS[cur].h;
      break;
    }
    case SETTING_FPS: {
      int cur = find_closest_int_preset(FPS_PRESETS, FPS_PRESET_COUNT, config->stream.fps);
      cur = (cur + direction + FPS_PRESET_COUNT) % FPS_PRESET_COUNT;
      config->stream.fps = FPS_PRESETS[cur];
      break;
    }
    case SETTING_BITRATE: {
      int v = config->stream.bitrate + direction * BITRATE_STEP_KBPS;
      if (v < BITRATE_MIN_KBPS) v = BITRATE_MIN_KBPS;
      if (v > BITRATE_MAX_KBPS) v = BITRATE_MAX_KBPS;
      config->stream.bitrate = v;
      break;
    }
    case SETTING_PACKETSIZE: {
      int v = config->stream.packetSize + direction * PACKETSIZE_STEP;
      if (v < PACKETSIZE_MIN) v = PACKETSIZE_MIN;
      if (v > PACKETSIZE_MAX) v = PACKETSIZE_MAX;
      config->stream.packetSize = v;
      break;
    }
    case SETTING_LOCALAUDIO:
      config->localaudio = !config->localaudio;
      break;
    case SETTING_QUITAPPAFTER:
      config->quitappafter = !config->quitappafter;
      break;
    case SETTING_VIEWONLY:
      config->viewonly = !config->viewonly;
      break;
    case SETTING_DISABLE_GAMEPAD:
      disable_gamepad = !disable_gamepad;
      break;
    case SETTING_SWAP_AB:
      swap_ab = !swap_ab;
      break;
    case SETTING_SWAP_XY:
      swap_xy = !swap_xy;
      break;
    case SETTING_MOUSE_MODE: {
      int cur = (int) mouse_mode;
      cur = (cur + direction + MOUSE_MODE_COUNT) % MOUSE_MODE_COUNT;
      mouse_mode = (mouse_modes) cur;
      break;
    }
    case SETTING_ROTATE: {
      int cur = find_closest_int_preset(ROTATE_PRESETS, ROTATE_PRESET_COUNT, config->rotate);
      cur = (cur + direction + ROTATE_PRESET_COUNT) % ROTATE_PRESET_COUNT;
      config->rotate = ROTATE_PRESETS[cur];
      break;
    }
    default:
      break;
  }
}

// Mirrors the auto-bitrate table in config_parse() (config.c) so the tip
// shown here always matches what Moonlight would pick automatically for
// the same resolution/fps.
static int recommended_bitrate_kbps(int width, int height, int fps) {
  int pixels = width * height;
  if (pixels <= 640 * 360) {
    return (int) (1000 * (fps / 30.0));
  } else if (pixels <= 854 * 480) {
    return (int) (1500 * (fps / 30.0));
  } else if (pixels <= 1366 * 768) {
    return (int) (5000 * (fps / 30.0));
  } else {
    return (int) (10000 * (fps / 30.0));
  }
}

// Writes "Label: value" for the given setting into buf.
static void settings_format(PCONFIGURATION config, int index, char* buf, size_t bufSize) {
  switch (index) {
    case SETTING_RESOLUTION:
      snprintf(buf, bufSize, "Resolution: %dx%d", config->stream.width, config->stream.height);
      break;
    case SETTING_FPS:
      snprintf(buf, bufSize, "FPS: %d", config->stream.fps);
      break;
    case SETTING_BITRATE:
      snprintf(buf, bufSize, "Bitrate: %d kbps", config->stream.bitrate);
      break;
    case SETTING_PACKETSIZE:
      snprintf(buf, bufSize, "Packet size: %d", config->stream.packetSize);
      break;
    case SETTING_APP:
      snprintf(buf, bufSize, "App: %s  (press \ue000 to edit)", config->app);
      break;
    case SETTING_LOCALAUDIO:
      snprintf(buf, bufSize, "Play audio on host too: %s", config->localaudio ? "On" : "Off");
      break;
    case SETTING_QUITAPPAFTER:
      snprintf(buf, bufSize, "Quit host app on disconnect: %s", config->quitappafter ? "On" : "Off");
      break;
    case SETTING_VIEWONLY:
      snprintf(buf, bufSize, "View only (no input sent): %s", config->viewonly ? "On" : "Off");
      break;
    case SETTING_DISABLE_GAMEPAD:
      snprintf(buf, bufSize, "Disable GamePad as a controller: %s", disable_gamepad ? "On" : "Off");
      break;
    case SETTING_SWAP_AB:
      snprintf(buf, bufSize, "Swap A/B (Xbox layout): %s", swap_ab ? "On" : "Off");
      break;
    case SETTING_SWAP_XY:
      snprintf(buf, bufSize, "Swap X/Y (Xbox layout): %s", swap_xy ? "On" : "Off");
      break;
    case SETTING_MOUSE_MODE:
      snprintf(buf, bufSize, "GamePad touch mode: %s", MOUSE_MODE_LABELS[(int) mouse_mode]);
      break;
    case SETTING_ROTATE:
      snprintf(buf, bufSize, "Rotate: %d degrees", config->rotate);
      break;
    default:
      buf[0] = '\0';
      break;
  }
}
// --- end Settings UI ---------------------------------------------------

// --- App picker: background fetch + spinner ------------------------------
//
// gs_applist() is a network round-trip to the host and can take the
// better part of a second. Doing it inline on the render thread (as an
// earlier version of this did) freezes the whole UI for that long with
// no feedback. This runs the fetch on a background OSThread -- mirroring
// the exact pattern input.c already uses for its own input thread -- so
// the render loop can keep animating a spinner while it waits.

#define APP_PICKER_MAX 32
static char* appPickerNames[APP_PICKER_MAX];
static int appPickerCount = 0;
static int appPickerSelected = 0;

static OSThread sAppListThread;
static uint8_t* sAppListThreadStack = NULL;
static volatile bool sAppListFetchRunning = false;
static volatile bool sAppListFetchDone = false;
static volatile bool sAppListFetchAbandoned = false;
static GS_CLIENT sAppListClient;
static PSERVER_DATA sAppListServer;

static void app_list_thread_deallocator(OSThread *thread, void *stack) {
  free(stack);
}

static int app_list_fetch_thread_proc(int argc, const char** argv) {
  for (int i = 0; i < appPickerCount; i++) {
    free(appPickerNames[i]);
  }
  appPickerCount = 0;

  PAPP_LIST list = NULL;
  if (gs_applist(sAppListClient, sAppListServer, &list) == GS_OK) {
    for (PAPP_LIST cur = list; cur != NULL && appPickerCount < APP_PICKER_MAX; cur = cur->next) {
      appPickerNames[appPickerCount++] = strdup(cur->name);
    }
  }

  // Written last, after all the data it guards is in place -- the main
  // thread only ever reads appPickerNames/appPickerCount after seeing
  // this flip via app_list_fetch_poll().
  sAppListFetchDone = true;
  return 0;
}

// Kicks off the background fetch. Returns false if the thread couldn't
// be created (caller should fall back to manual entry in that case).
static bool app_list_fetch_start(GS_CLIENT client, PSERVER_DATA server) {
  if (sAppListFetchRunning) {
    return false;
  }

  // gs_applist() does a real HTTPS request (cURL + mbedTLS) plus XML
  // parsing -- TLS handshakes in particular can use a fair amount of
  // stack. The rest of this codebase's own precedent for a background
  // thread (start_input_thread) uses 4MB for a far simpler alarm-wait
  // loop; matching that here rather than guessing a smaller number,
  // since a stack overflow would be a hard crash, not a graceful
  // failure, and this thread is short-lived and freed right after use.
  const int stack_size = 4 * 1024 * 1024;
  sAppListThreadStack = (uint8_t*) memalign(16, stack_size);
  if (!sAppListThreadStack) {
    return false;
  }

  sAppListClient = client;
  sAppListServer = server;
  sAppListFetchDone = false;
  sAppListFetchAbandoned = false;

  if (!OSCreateThread(&sAppListThread, app_list_fetch_thread_proc, 0, NULL,
                       sAppListThreadStack + stack_size, stack_size,
                       0x10, OS_THREAD_ATTRIB_AFFINITY_ANY)) {
    free(sAppListThreadStack);
    sAppListThreadStack = NULL;
    return false;
  }

  sAppListFetchRunning = true;
  OSSetThreadName(&sAppListThread, "AppListFetch");
  OSSetThreadDeallocator(&sAppListThread, app_list_thread_deallocator);
  OSResumeThread(&sAppListThread);
  return true;
}

// Call once per frame while a fetch is running. Returns true the frame
// it finishes (and joins/cleans up the thread that frame).
static bool app_list_fetch_poll(void) {
  if (!sAppListFetchRunning || !sAppListFetchDone) {
    return false;
  }

  OSJoinThread(&sAppListThread, NULL);
  sAppListFetchRunning = false;
  return true;
}

// If the user backs out of the settings screen while a fetch is still
// running (see STATE_SETTINGS's B handling under fetchingApps), we
// can't safely kill an OS thread that may be blocked inside cURL/
// mbedTLS -- so instead we let it finish naturally and just mark it
// abandoned. Call this once per frame regardless of app state (see the
// top of the main loop) so an abandoned fetch still gets joined and its
// results discarded once it actually completes, instead of leaving
// sAppListFetchRunning stuck true forever (which would silently break
// every future attempt to open the app picker).
static void app_list_fetch_reap_if_abandoned(void) {
  if (sAppListFetchAbandoned && app_list_fetch_poll()) {
    for (int i = 0; i < appPickerCount; i++) {
      free(appPickerNames[i]);
    }
    appPickerCount = 0;
    sAppListFetchAbandoned = false;
  }
}
// --- end app picker --------------------------------------------------

// --- Branding footer ---------------------------------------------------
//
// Small logo + fork/credit text, bottom-right corner. Kept as shared
// helpers so every menu screen renders it identically instead of hand
// -placing text on each one. Deliberately not drawn on STATE_STREAMING,
// STATE_ENTER_IP, or STATE_RECONNECTING -- those are action/transient
// screens where a decorative footer would just be visual noise, not the
// "resting" menu screens where branding actually belongs.
//
// Split into a text part and an icon part on purpose: the text is just
// Font_Print calls (safe to run any time, before a frame's render pass
// even starts), but the icon is a live GX2 draw call that MUST run
// inside an active WHBGfxBeginRenderTV()/DRC() block. The earlier,
// combined version of this function called Image_Draw() for the icon
// as a standalone call before any render target was bound for the
// frame -- meaning it drew against whatever GX2 state was left over
// from the previous frame. That's what caused the smeared, trailing
// visual glitch: it wasn't following the cursor, it was rendering
// against stale, out-of-sync buffer state every single frame.
static void compute_branding_icon_rect(int* iconX, int* iconY, int* iconSize) {
  *iconSize = 25;

  Font_SetSize(10);
  const char* line1 = "Delta062 Fork";
  const char* line2 = "Original by GaryOderNichts";
  uint32_t width1 = Font_GetTextWidth(line1);
  uint32_t width2 = Font_GetTextWidth(line2);
  uint32_t textBlockWidth = width1 > width2 ? width1 : width2;

  int textRightEdge = FONT_BUFFER_WIDTH - SCREEN_MARGIN;
  *iconX = textRightEdge - (int) textBlockWidth - 5 - *iconSize;
  *iconY = FONT_BUFFER_HEIGHT - SCREEN_MARGIN - *iconSize;
}

// Text only -- safe to call any time before the frame's render pass.
static void draw_branding_text(void) {
  int iconX, iconY, iconSize;
  compute_branding_icon_rect(&iconX, &iconY, &iconSize);

  Font_SetSize(10);
  uint32_t lineHeight = Font_GetLineHeight();
  const char* line1 = "Delta062 Fork";
  const char* line2 = "Original by GaryOderNichts";
  uint32_t width1 = Font_GetTextWidth(line1);
  uint32_t width2 = Font_GetTextWidth(line2);
  int textRightEdge = FONT_BUFFER_WIDTH - SCREEN_MARGIN;
  int textY = iconY + (iconSize / 2) - (int) lineHeight;

  Font_SetColor(170, 170, 210, 210);
  Font_Print((uint32_t) (textRightEdge - (int) width1), (uint32_t) textY, line1);
  Font_SetColor(130, 130, 150, 190);
  Font_Print((uint32_t) (textRightEdge - (int) width2), (uint32_t) (textY + lineHeight), line2);
}

// Icon only -- MUST be called inside an active render pass (see
// draw_frame_with_background, or the manual TV/DRC sequencing in
// STATE_SETTINGS).
static void draw_branding_icon(const Image* logo, bool logoLoaded) {
  if (!logoLoaded) {
    return;
  }
  int iconX, iconY, iconSize;
  compute_branding_icon_rect(&iconX, &iconY, &iconSize);
  Image_Draw(logo, (float) iconX, (float) iconY, (float) iconSize, (float) iconSize);
}

// --- end branding footer ------------------------------------------------

// --- Status footer (bottom-left) ----------------------------------------
//
// Error/status text used to be printed at a hardcoded Y right after the
// menu's "Press X" lines -- fine when that block was 3 lines, broken
// once more prompts got added over several rounds and nobody revisited
// the hardcoded position. Anchoring this to the bottom of the screen
// instead means it can never collide with the menu content above,
// regardless of how many lines that grows to later. The swap-mode
// notice sits at the very bottom; a status message (which may be
// multi-line) grows upward from just above it, so the two can't
// collide with each other either.
// Standalone -- shown on every non-streaming screen (not just
// Disconnected/Connected) so the remapping is never a surprise
// regardless of which screen you're currently on. No-op when neither
// swap is on; describes whichever combination actually is.
static void draw_swap_warning(void) {
  if (!swap_ab && !swap_xy) {
    return;
  }
  Font_SetSize(14);
  uint32_t lineHeight = Font_GetLineHeight();
  Font_SetColor(255, 165, 0, 255);

  const char* message;
  if (swap_ab && swap_xy) {
    message = "XBOX MODE ACTIVE -- A/B and X/Y swapped";
  } else if (swap_ab) {
    message = "XBOX MODE ACTIVE -- A/B swapped";
  } else {
    message = "XBOX MODE ACTIVE -- X/Y swapped";
  }

  Font_Print(SCREEN_MARGIN, (uint32_t) (FONT_BUFFER_HEIGHT - SCREEN_MARGIN - (int) lineHeight), message);
}

static void draw_status_footer(bool isError, const char* message) {
  Font_SetSize(14);
  uint32_t lineHeight = Font_GetLineHeight();

  int bottomAnchor = FONT_BUFFER_HEIGHT - SCREEN_MARGIN - (int) lineHeight;

  draw_swap_warning();
  if (swap_ab || swap_xy) {
    bottomAnchor -= (int) lineHeight + 4;
  }

  if (message[0] != '\0') {
    int numLines = 1;
    for (const char* p = message; *p; p++) {
      if (*p == '\n') {
        numLines++;
      }
    }
    int messageY = bottomAnchor - (numLines - 1) * (int) lineHeight;

    if (isError) {
      Font_SetColor(255, 70, 70, 255);
    } else {
      Font_SetColor(80, 220, 80, 255);
    }
    Font_Print(SCREEN_MARGIN, (uint32_t) messageY, message);
  }
}
// --- end status footer ----------------------------------------------------

// --- Inline button badges (X/Y) -----------------------------------------
//
// A/B use the font's own \ue000/\ue001 private-use glyphs, which render
// correctly as circled icons (confirmed on real hardware). X/Y never
// had a verified codepoint -- the first guess rendered wrong, and
// there's no documented source for the correct one. Rather than guess
// a third time, this draws an actual circle image behind a plain "X"/
// "Y" character instead, which is correct regardless of what the
// system font's private-use area happens to map.
//
// Placing a badge mid-sentence needs two things that happen at
// different times: the letter is plain text (Font_Print, accumulated
// into the text buffer immediately) but the circle behind it is a live
// GX2 draw call that can only happen inside the actual render pass
// later. So draw_button_badge() prints the letter now and queues the
// circle's position; draw_pending_badges() -- called from inside the
// render pass, same as the branding icon -- actually draws the queued
// circles, all before Font_Draw() blits the accumulated text on top.

#define MAX_PENDING_BADGES 8
static float sPendingBadgeX[MAX_PENDING_BADGES];
static float sPendingBadgeY[MAX_PENDING_BADGES];
static float sPendingBadgeSize[MAX_PENDING_BADGES];
static int sPendingBadgeCount = 0;

static void reset_pending_badges(void) {
  sPendingBadgeCount = 0;
}

// Prints `letter` centered in a circle badge at (x, y), queues the
// circle for drawing later, and returns the total width consumed (so
// the caller can continue printing the rest of a sentence after it).
// x/y are baseline-ish coordinates matching Font_Print's own (x, y)
// convention for whatever size is currently set via Font_SetSize().
static uint32_t draw_button_badge(uint32_t x, uint32_t y, char letter) {
  uint32_t lineHeight = Font_GetLineHeight();
  float badgeSize = (float) lineHeight * 0.9f;

  // Font_Print's y is the text BASELINE, not the top -- most of a
  // glyph's height sits above y (ascent), with only a small amount
  // below for descenders. The badge needs to be positioned around
  // that same baseline, not treat y as the circle's top edge.
  float badgeTop = (float) y - lineHeight * 0.75f;

  if (sPendingBadgeCount < MAX_PENDING_BADGES) {
    sPendingBadgeX[sPendingBadgeCount] = (float) x;
    sPendingBadgeY[sPendingBadgeCount] = badgeTop;
    sPendingBadgeSize[sPendingBadgeCount] = badgeSize;
    sPendingBadgeCount++;
  }

  char letterStr[2] = {letter, '\0'};
  uint32_t letterWidth = Font_GetTextWidth(letterStr);
  uint32_t letterX = x + (uint32_t) ((badgeSize - letterWidth) / 2.0f);

  // Save/restore the caller's color around the letter -- without this,
  // any line using a non-white color (e.g. the Help screen's light
  // grey list) would silently end up white for everything printed
  // after the badge, since nothing else was resetting it back.
  uint8_t prevR, prevG, prevB, prevA;
  Font_GetColor(&prevR, &prevG, &prevB, &prevA);

  Font_SetColor(255, 255, 255, 255);
  Font_Print(letterX, y, letterStr);
  Font_SetColor(prevR, prevG, prevB, prevA);

  return (uint32_t) badgeSize + 3;
}

// Must be called inside an active render pass (see draw_frame_with_
// background), before Font_Draw() -- same requirement as
// draw_branding_icon() and for the same reason.
static void draw_pending_badges(const Image* badge, bool badgeLoaded) {
  if (!badgeLoaded) {
    return;
  }
  for (int i = 0; i < sPendingBadgeCount; i++) {
    Image_Draw(badge, sPendingBadgeX[i], sPendingBadgeY[i], sPendingBadgeSize[i], sPendingBadgeSize[i]);
  }
}
// --- end inline button badges ------------------------------------------

// --- Background + frame presentation --------------------------------------
//
// Font_Draw_TVDRC() does begin/clear/draw/present all in one call, with
// no hook to insert anything between the clear and the text -- which is
// exactly why the on-screen keyboard needed its own manual TV/DRC
// sequencing earlier. This does the same thing for a full-screen
// background image and an optional translucent header accent bar: draw
// them right after the clear, then let the (already-accumulated) text
// draw on top of everything in the same frame. Pass headerPanelHeight
// as 0 to skip the header bar.
static void draw_frame_with_background(const Image* bg, bool bgLoaded,
                                        const Image* headerPanel, bool headerPanelLoaded,
                                        int headerPanelHeight,
                                        const Image* logo, bool logoLoaded,
                                        const Image* badge, bool badgeLoaded) {
  WHBGfxBeginRender();

  WHBGfxBeginRenderTV();
  WHBGfxClearColor(GX2_CLEAR_COLOR);
  if (bgLoaded) {
    Image_Draw(bg, 0.0f, 0.0f, (float) FONT_BUFFER_WIDTH, (float) FONT_BUFFER_HEIGHT);
  }
  if (headerPanelLoaded && headerPanelHeight > 0) {
    Image_Draw(headerPanel, 0.0f, 0.0f, (float) FONT_BUFFER_WIDTH, (float) headerPanelHeight);
  }
  draw_branding_icon(logo, logoLoaded);
  draw_pending_badges(badge, badgeLoaded);
  Font_Draw();
  WHBGfxFinishRenderTV();

  WHBGfxBeginRenderDRC();
  WHBGfxClearColor(GX2_CLEAR_COLOR);
  if (bgLoaded) {
    Image_Draw(bg, 0.0f, 0.0f, (float) FONT_BUFFER_WIDTH, (float) FONT_BUFFER_HEIGHT);
  }
  if (headerPanelLoaded && headerPanelHeight > 0) {
    Image_Draw(headerPanel, 0.0f, 0.0f, (float) FONT_BUFFER_WIDTH, (float) headerPanelHeight);
  }
  draw_branding_icon(logo, logoLoaded);
  draw_pending_badges(badge, badgeLoaded);
  Font_Draw();
  WHBGfxFinishRenderDRC();

  WHBGfxFinishRender();
}
// --- end background + frame presentation -----------------------------

static int get_app_id(GS_CLIENT client, PSERVER_DATA server, const char *name) {
  PAPP_LIST list = NULL;
  if (gs_applist(client, server, &list) != GS_OK) {
    fprintf(stderr, "Can't get app list\n");
    return -1;
  }

  while (list != NULL) {
    if (strcmp(list->name, name) == 0)
      return list->id;

    list = list->next;
  }
  return -1;
}

static int stream(GS_CLIENT client, PSERVER_DATA server, PCONFIGURATION config) {
  int appId = get_app_id(client, server, config->app);
  if (appId<0) {
    fprintf(stderr, "Can't find app %s\n", config->app);
    sprintf(message_buffer, "Can't find app %s\n", config->app);
    is_error = 1;
    return -1;
  }

  int gamepads = wiiu_input_num_controllers();
  int gamepad_mask = 0;
  for (int i = 0; i < gamepads; i++)
    gamepad_mask = (gamepad_mask << 1) + 1;

  int ret = gs_start_app(client, server, &config->stream, appId, server->isGfe, config->sops, config->localaudio, gamepad_mask);
  if (ret < 0) {
    if (ret == GS_NOT_SUPPORTED_4K)
      fprintf(stderr, "Server doesn't support 4K\n");
    else if (ret == GS_NOT_SUPPORTED_MODE)
      fprintf(stderr, "Server doesn't support %dx%d (%d fps) or remove --nounsupported option\n", config->stream.width, config->stream.height, config->stream.fps);
    else if (ret == GS_NOT_SUPPORTED_SOPS_RESOLUTION)
      fprintf(stderr, "Optimal Playable Settings isn't supported for the resolution %dx%d, use supported resolution or add --nosops option\n", config->stream.width, config->stream.height);
    else if (ret == GS_ERROR)
      fprintf(stderr, "Gamestream error: %s\n", gs_get_error_message());
    else
      fprintf(stderr, "Errorcode starting app: %d\n", ret);
      
    sprintf(message_buffer, "Errorcode starting app: %d\n", ret);
    is_error = 1;
    return -1;
  }


  if (config->debug_level > 0) {
    printf("Stream %d x %d, %d fps, %d kbps\n", config->stream.width, config->stream.height, config->stream.fps, config->stream.bitrate);
  }

  if (LiStartConnection(&server->serverInfo, &config->stream, &connection_callbacks, &decoder_callbacks_wiiu, &audio_callbacks_wiiu, NULL, 0, config->audio_device, 0) != 0) {
    fprintf(stderr, "Failed to start connection\n");
    sprintf(message_buffer, "Failed to start connection\n");
    is_error = 1;
    return -1;
  }

  return 0;
}

int main(int argc, char* argv[]) {
  wiiu_proc_init();

#ifdef DEBUG
  Debug_Init();
  printf("Moonlight Wii U started\n");
#endif

  WHBGfxInit();
  wiiu_setup_renderstate();

  SDL_InitSubSystem(SDL_INIT_AUDIO);

  wiiu_net_init();

  wiiu_input_init();

  Font_Init();
  Image_Init();

  Image logo;
  bool logoLoaded = Image_Load(&logo, "/vol/content/logo.png");
  Image bgGradient;
  bool bgGradientLoaded = Image_Load(&bgGradient, "/vol/content/bg_gradient.png");
  Image panelImg;
  bool panelLoaded = Image_Load(&panelImg, "/vol/content/panel.png");
  Image highlightImg;
  bool highlightLoaded = Image_Load(&highlightImg, "/vol/content/highlight.png");
  Image badgeImg;
  bool badgeLoaded = Image_Load(&badgeImg, "/vol/content/badge.png");
  // A missing/failed-to-load asset is never fatal -- every draw call
  // below checks its own *Loaded flag and just skips that visual, so a
  // bad SD card write or an unpackaged CONTENT folder degrades to plain
  // text/flat color instead of crashing the app.

  Font_SetSize(24);
  Font_SetColor(255, 255, 255, 255);
  Font_Print(8, 58, "Reading configuration...");
  Font_Draw_TVDRC();

  CONFIGURATION config;
  config_parse(argc, argv, &config);

  // TODO
  config.unsupported = true;
  config.sops = false;

  if (config.address == NULL) {
    // No address in moonlight.conf and nothing saved from a previous
    // on-console entry either -- ask for one instead of dead-ending here.
    state = STATE_ENTER_IP;
  }
  else {
    char host_config_file[PATH_MAX];
    snprintf(host_config_file, PATH_MAX, "/vol/external01/moonlight/hosts/%s.conf", config.address);
    if (access(host_config_file, R_OK) != -1)
      config_file_parse(host_config_file, &config);

    // Only auto-connect if the user explicitly opted into that via
    // moonlight.conf's `autostream` option. Without this gate, every
    // launch would silently attempt a connection to whatever address
    // was last saved -- fine if the host happens to be reachable, but
    // a stuck-feeling wait-then-bounce-to-menu if it isn't. Landing on
    // the menu with the address ready to go (one A press away) is the
    // better default; `autostream` remains the explicit way to get the
    // old behavior back.
    state = autostream ? STATE_CONNECTING : STATE_DISCONNECTED;
  }

  wiiu_stream_init(config.stream.width, config.stream.height);

  GS_CLIENT client = gs_new(config.key_dir);
  if (client == NULL && gs_get_error(NULL) == GS_BAD_CONF) {
    if (gs_conf_init(config.key_dir) != GS_OK) {
      fprintf(stderr, "Failed to create client info: %s\n", gs_get_error_message());
      Font_Clear();
      Font_Printf(8, 58, "Failed to create client info:\n %s.", gs_get_error_message());
      state = STATE_INVALID;
    } else {
      client = gs_new(config.key_dir);
    }
  }

  if (client == NULL) {
    fprintf(stderr, "Failed to create GameStream client: %s\n", gs_get_error_message());
    Font_Clear();
    Font_Printf(8, 58, "Failed to create GameStream client:\n %s.", gs_get_error_message());
    state = STATE_INVALID;
  }

  SERVER_DATA server;
  int reconnect_stream_after_connect = 0;
  int settingsReturnState = STATE_DISCONNECTED;
  int helpReturnState = STATE_DISCONNECTED;
  int glyphDebugReturnState = STATE_DISCONNECTED;
  while (wiiu_proc_running()) {
    // Runs regardless of which screen is active, so an app-list fetch
    // abandoned via B (see STATE_SETTINGS) still gets its thread joined
    // and results discarded once it actually finishes, instead of
    // leaving app_list_fetch_start() permanently unable to start a new
    // one.
    app_list_fetch_reap_if_abandoned();

    switch (state) {
      case STATE_INVALID: {
        draw_swap_warning();
        Font_Draw_TVDRC();
        break;
      }
      case STATE_DISCONNECTED: {
        Font_Clear();
        reset_pending_badges();

        uint32_t y = SCREEN_MARGIN;
        Font_SetSize(24);

        // Status dot colored by connection state, printed separately
        // from the title so it can have its own color -- Font_Print
        // only takes one color per call, so the dot and the title text
        // are two calls rather than one.
        Font_SetColor(230, 80, 80, 255);
        Font_Print(SCREEN_MARGIN, y, "\u25cf");
        uint32_t dotWidth = Font_GetTextWidth("\u25cf");

        Font_SetColor(255, 255, 255, 255);
        Font_Printf(SCREEN_MARGIN + dotWidth + 6, y, "Moonlight Wii U %s (Disconnected)", VERSION_STRING);
        y += Font_GetLineHeight();

        Font_SetColor(140, 140, 210, 255);
        draw_divider(SCREEN_MARGIN, y);
        y += Font_GetLineHeight() + 4;

        Font_SetColor(255, 255, 255, 255);
        Font_Printf(SCREEN_MARGIN, y, "Press \ue000 to connect to %s", config.address);
        y += Font_GetLineHeight();

        // Y/X use an actual drawn circle badge instead of a font glyph
        // (see draw_button_badge) -- A/B's \ue000/\ue001 glyphs are
        // confirmed correct on hardware, but there's no verified
        // codepoint for X/Y, and guessing wrong a second time isn't
        // worth another test cycle.
        uint32_t prefixWidth = Font_GetTextWidth("Press ");
        Font_Print(SCREEN_MARGIN, y, "Press ");
        uint32_t badgeWidth = draw_button_badge(SCREEN_MARGIN + prefixWidth, y, 'Y');
        Font_Print(SCREEN_MARGIN + prefixWidth + badgeWidth, y, "to change the server address");
        y += Font_GetLineHeight();

        Font_Print(SCREEN_MARGIN, y, "Press ");
        badgeWidth = draw_button_badge(SCREEN_MARGIN + prefixWidth, y, 'X');
        Font_Print(SCREEN_MARGIN + prefixWidth + badgeWidth, y, "for settings");
        y += Font_GetLineHeight();

        // B is now consistently "back/cancel" on every screen (it used
        // to also mean Help here, and Pair on Connected -- two
        // different meanings on two screens). Minus is now
        // consistently "Help" everywhere instead.
        Font_Print(SCREEN_MARGIN, y, "Minus (-) for help & controller shortcuts");

        draw_status_footer(is_error, message_buffer);
        draw_branding_text();
        draw_frame_with_background(&bgGradient, bgGradientLoaded, &panelImg, panelLoaded, 76, &logo, logoLoaded, &badgeImg, badgeLoaded);

        uint32_t btns = wiiu_input_buttons_triggered();
        if (btns & VPAD_BUTTON_A) {
          message_buffer[0] = '\0';
          state = STATE_CONNECTING;
        } else if (btns & VPAD_BUTTON_Y) {
          message_buffer[0] = '\0';
          state = STATE_ENTER_IP;
        } else if (btns & VPAD_BUTTON_X) {
          settingsReturnState = STATE_DISCONNECTED;
          state = STATE_SETTINGS;
        } else if (btns & VPAD_BUTTON_MINUS) {
          helpReturnState = STATE_DISCONNECTED;
          state = STATE_HELP;
        } else if (btns & VPAD_BUTTON_ZR) {
          glyphDebugReturnState = STATE_DISCONNECTED;
          state = STATE_GLYPH_DEBUG;
        }
        break;
      }
      case STATE_CONNECTING: {
        printf("Connecting to %s...\n", config.address);

        // Consumed exactly once per attempt, right here, regardless of
        // outcome. Previously this flag was only cleared in the success
        // path, so a reconnect attempt that failed at this connecting
        // step (as opposed to failing later mid-stream) left it stuck
        // set -- meaning the next unrelated successful manual connect
        // would silently jump straight into streaming instead of
        // stopping at the Connected menu.
        bool wasReconnecting = reconnect_stream_after_connect;
        reconnect_stream_after_connect = 0;

        Font_Clear();
        Font_SetSize(24);
        Font_SetColor(255, 255, 255, 255);

        Font_Printf(SCREEN_MARGIN, SCREEN_MARGIN, "Connecting to %s...\n", config.address);
        draw_swap_warning();
        Font_Draw_TVDRC();

        int ret;
        bool connectFailed = false;
        if ((ret = gs_get_status(client, &server, config.address, config.unsupported)) == GS_OUT_OF_MEMORY) {
          fprintf(stderr, "Not enough memory\n");
          sprintf(message_buffer, "Not enough memory\n");
          is_error = 1;
          connectFailed = true;
        } else if (ret == GS_ERROR) {
          fprintf(stderr, "Gamestream error: %s\n", gs_get_error_message());
          sprintf(message_buffer, "Gamestream error:\n%s\n", gs_get_error_message());
          is_error = 1;
          connectFailed = true;
        } else if (ret == GS_INVALID) {
          fprintf(stderr, "Invalid data received from server: %s\n", gs_get_error_message());
          sprintf(message_buffer, "Invalid data received from server:\n%s\n", gs_get_error_message());
          is_error = 1;
          connectFailed = true;
        } else if (ret == GS_UNSUPPORTED_VERSION) {
          fprintf(stderr, "Unsupported version: %s\n", gs_get_error_message());
          sprintf(message_buffer, "Unsupported version:\n%s\n", gs_get_error_message());
          is_error = 1;
          connectFailed = true;
        } else if (ret != GS_OK) {
          fprintf(stderr, "Can't connect to server %s\n", config.address);
          sprintf(message_buffer, "Can't connect to server\n");
          is_error = 1;
          connectFailed = true;
        }

        if (connectFailed) {
          // If this failure happened during an auto-reconnect attempt
          // (not just an initial stream drop), it deserves the same
          // retry budget as a mid-stream failure -- otherwise the
          // "Attempt X of 3" promise on the reconnecting screen is a
          // lie whenever the host is still unreachable by the time the
          // first retry fires.
          if (wasReconnecting && reconnect_attempts_remaining > 0) {
            reconnect_attempts_remaining--;
            pending_auto_reconnect = 1;
            reconnect_deadline_ms = (uint64_t) OSTicksToMilliseconds(OSGetTime()) + AUTO_RECONNECT_DELAY_MS;
            state = STATE_RECONNECTING;
          } else {
            pending_auto_reconnect = 0;
            state = STATE_DISCONNECTED;
          }
          break;
        }

        if (config.debug_level > 0) {
          printf("NVIDIA %s, GFE %s (%s, %s)\n", server.gpuType, server.serverInfo.serverInfoGfeVersion, server.gsVersion, server.serverInfo.serverInfoAppVersion);
          printf("Server codec flags: 0x%x\n", server.serverInfo.serverCodecModeSupport);
        }

        if (autostream || wasReconnecting) {
          state = STATE_START_STREAM;
          break;
        }

        state = STATE_CONNECTED;
        break;
      }
      case STATE_CONNECTED: {
        Font_Clear();
        reset_pending_badges();

        uint32_t y = SCREEN_MARGIN;
        Font_SetSize(24);

        Font_SetColor(90, 230, 120, 255);
        Font_Print(SCREEN_MARGIN, y, "\u25cf");
        uint32_t dotWidth = Font_GetTextWidth("\u25cf");

        Font_SetColor(255, 255, 255, 255);
        Font_Printf(SCREEN_MARGIN + dotWidth + 6, y, "Moonlight Wii U %s (Connected to %s)", VERSION_STRING, config.address);
        y += Font_GetLineHeight();

        Font_SetColor(140, 140, 210, 255);
        draw_divider(SCREEN_MARGIN, y);
        y += Font_GetLineHeight() + 4;

        Font_SetColor(255, 255, 255, 255);
        Font_Printf(SCREEN_MARGIN, y, "Press \ue000 to stream\nPress Plus (+) to pair\nPress \ue001 to disconnect");
        y += Font_GetLineHeight() * 3;

        uint32_t prefixWidth = Font_GetTextWidth("Press ");
        Font_Print(SCREEN_MARGIN, y, "Press ");
        uint32_t badgeWidth = draw_button_badge(SCREEN_MARGIN + prefixWidth, y, 'Y');
        Font_Print(SCREEN_MARGIN + prefixWidth + badgeWidth, y, "to change the server address");
        y += Font_GetLineHeight();

        Font_Print(SCREEN_MARGIN, y, "Press ");
        badgeWidth = draw_button_badge(SCREEN_MARGIN + prefixWidth, y, 'X');
        Font_Print(SCREEN_MARGIN + prefixWidth + badgeWidth, y, "for settings");
        y += Font_GetLineHeight();

        Font_Print(SCREEN_MARGIN, y, "Press Minus (-) for help & controller shortcuts");
        y += Font_GetLineHeight();

        Font_SetColor(160, 160, 190, 255);
        Font_Print(SCREEN_MARGIN, y, "Want to launch something other than Steam? See Settings > App.");

        draw_status_footer(is_error, message_buffer);
        draw_branding_text();
        draw_frame_with_background(&bgGradient, bgGradientLoaded, &panelImg, panelLoaded, 76, &logo, logoLoaded, &badgeImg, badgeLoaded);

        uint32_t btns = wiiu_input_buttons_triggered();
        if (btns & VPAD_BUTTON_A) {
          message_buffer[0] = '\0';
          state = STATE_START_STREAM;
        } else if (btns & VPAD_BUTTON_PLUS) {
          message_buffer[0] = '\0';
          state = STATE_PAIRING;
        } else if (btns & VPAD_BUTTON_Y) {
          message_buffer[0] = '\0';
          state = STATE_ENTER_IP;
        } else if (btns & VPAD_BUTTON_X) {
          settingsReturnState = STATE_CONNECTED;
          state = STATE_SETTINGS;
        } else if (btns & VPAD_BUTTON_MINUS) {
          helpReturnState = STATE_CONNECTED;
          state = STATE_HELP;
        } else if (btns & VPAD_BUTTON_ZR) {
          glyphDebugReturnState = STATE_CONNECTED;
          state = STATE_GLYPH_DEBUG;
        } else if (btns & VPAD_BUTTON_B) {
          // No live connection to tear down here (that only exists
          // once actually streaming) -- this is just "go back to the
          // menu I'd reach if I hadn't connected", which is what B
          // means everywhere else too.
          message_buffer[0] = '\0';
          state = STATE_DISCONNECTED;
        }
        break;
      }
      case STATE_PAIRING: {
        char pin[5];
        sprintf(pin, "%d%d%d%d", (unsigned)random() % 10, (unsigned)random() % 10, (unsigned)random() % 10, (unsigned)random() % 10);
        printf("Please enter the following PIN on the target PC: %s\n", pin);
        Font_Clear();
        Font_SetSize(24);
        Font_SetColor(255, 255, 255, 255);
        Font_Printf(SCREEN_MARGIN, SCREEN_MARGIN, "Please enter the following PIN on the target PC:\n%s\n", pin);
        draw_swap_warning();
        Font_Draw_TVDRC();
        gs_set_timeout(client, 60);
        if (gs_pair(client, &server, &pin[0]) != GS_OK) {
          fprintf(stderr, "Failed to pair to server: %s\n", gs_get_error_message());
          sprintf(message_buffer, "Failed to pair to server:\n%s\n", gs_get_error_message());
          is_error = 1;
        } else {
          printf("Succesfully paired\n");
          sprintf(message_buffer, "Succesfully paired\n");
          is_error = 0;
        }
        gs_set_timeout(client, 5);

        // wrong state, make sure we reconnect first
        if (server.currentGame != 0) {
          state = STATE_DISCONNECTED;
          break;
        }

        state = STATE_CONNECTED;
        break;
      }
      case STATE_START_STREAM: {
        // Free the branding assets' GPU texture memory before the heavy
        // part of streaming (video decode buffers, GX2 texture pool)
        // gets set up -- this is a genuinely memory-constrained console,
        // and a decorative logo has no business competing with the
        // actual video pipeline for VRAM. Reloaded again in
        // STATE_STOP_STREAM (or right below, if the stream never
        // actually starts) once we're back in menu territory.
        if (logoLoaded) {
          Image_Free(&logo);
          logoLoaded = false;
        }
        if (bgGradientLoaded) {
          Image_Free(&bgGradient);
          bgGradientLoaded = false;
        }
        if (panelLoaded) {
          Image_Free(&panelImg);
          panelLoaded = false;
        }
        if (highlightLoaded) {
          Image_Free(&highlightImg);
          highlightLoaded = false;
        }
        if (badgeLoaded) {
          Image_Free(&badgeImg);
          badgeLoaded = false;
        }

        Font_Clear();
        Font_SetSize(24);
        Font_SetColor(255, 255, 255, 255);

        Font_Print(SCREEN_MARGIN, SCREEN_MARGIN, "Starting stream...");
        draw_swap_warning();
        Font_Draw_TVDRC();

        if (server.paired) {
          // Wii U only supports H264
          config.stream.supportedVideoFormats = VIDEO_FORMAT_H264;

          if (stream(client, &server, &config) == 0) {
            wiiu_proc_set_home_enabled(0);
            start_input_thread();
            reconnect_attempts_remaining = AUTO_RECONNECT_MAX_ATTEMPTS;
            state = STATE_STREAMING;
            break;
          }
        }
        else {
          printf("You must pair with the PC first\n");
          sprintf(message_buffer, "You must pair with the PC first\n");
          is_error = 1;
        }

        // Stream never actually started (not paired, or stream() failed)
        // -- we're going straight back to a menu screen, so bring the
        // branding back rather than leaving it dark until the next
        // successful stream/stop cycle.
        logoLoaded = Image_Load(&logo, "/vol/content/logo.png");
        bgGradientLoaded = Image_Load(&bgGradient, "/vol/content/bg_gradient.png");
        panelLoaded = Image_Load(&panelImg, "/vol/content/panel.png");
        highlightLoaded = Image_Load(&highlightImg, "/vol/content/highlight.png");
        badgeLoaded = Image_Load(&badgeImg, "/vol/content/badge.png");

        state = STATE_CONNECTED;
        break;
      }
      case STATE_ENTER_IP: {
        static bool kbdOpen = false;

        if (!kbdOpen) {
          kbdOpen = Keyboard_Open(config.address, "IP address or hostname, e.g. 192.168.1.100", 255);
          if (!kbdOpen) {
            // Couldn't allocate the keyboard (very low on memory). Fall
            // back to whatever state makes sense rather than looping here.
            sprintf(message_buffer, "Couldn't open the keyboard.\n");
            is_error = 1;
            state = config.address != NULL ? STATE_DISCONNECTED : STATE_INVALID;
            break;
          }
        }

        Keyboard_Update();

        Font_Clear();
        Font_SetSize(24);
        Font_SetColor(255, 255, 255, 255);
        uint32_t y = SCREEN_MARGIN;
        Font_Printf(SCREEN_MARGIN, y, "Moonlight Wii U %s", VERSION_STRING);
        y += Font_GetLineHeight();
        draw_divider(SCREEN_MARGIN, y);
        y += Font_GetLineHeight() + 4;
        Font_Printf(SCREEN_MARGIN, y, "Enter your Sunshine/GFE PC's IP address or hostname.\n"
                           "Press \ue001 to cancel.");
        draw_swap_warning();

        WHBGfxBeginRender();

        WHBGfxBeginRenderTV();
        WHBGfxClearColor(GX2_CLEAR_COLOR);
        Font_Draw();
        Keyboard_DrawTV();
        WHBGfxFinishRenderTV();

        WHBGfxBeginRenderDRC();
        WHBGfxClearColor(GX2_CLEAR_COLOR);
        Font_Draw();
        Keyboard_DrawDRC();
        WHBGfxFinishRenderDRC();

        WHBGfxFinishRender();

        bool okPressed = Keyboard_IsDone();
        bool cancelled = Keyboard_WasCancelled();

        if (okPressed || cancelled) {
          const char* text = Keyboard_GetText();
          bool gotText = okPressed && text[0] != '\0';

          char* newAddress = gotText ? strdup(text) : NULL;

          Keyboard_Close();
          kbdOpen = false;

          if (newAddress != NULL) {
            if (config.address != NULL) {
              free(config.address);
            }
            config.address = newAddress;
            config_save_address(config.address);

            message_buffer[0] = '\0';
            is_error = 0;
            state = STATE_CONNECTING;
          } else if (config.address != NULL) {
            // Cancelled, but we already had a working address -- go back to it.
            state = STATE_DISCONNECTED;
          } else {
            // Cancelled with nothing set yet -- keep asking rather than
            // dead-ending with no way to enter an address at all.
            state = STATE_ENTER_IP;
          }
        }

        break;
      }
      case STATE_SETTINGS: {
        static int selected = 0;
        static bool editingApp = false;
        static bool kbdOpen = false;
        static bool pickingApp = false;
        static bool fetchingApps = false;

        if (editingApp) {
          if (!kbdOpen) {
            kbdOpen = Keyboard_Open(config.app, "App name as it appears in Sunshine/GFE", 255);
            if (!kbdOpen) {
              editingApp = false;
            }
          }

          if (kbdOpen) {
            Keyboard_Update();
          }
        }

        Font_Clear();
        reset_pending_badges();

        // Layout note: Y positions here are computed from
        // Font_GetLineHeight() (the font's real per-size line advance)
        // rather than guessed pixel constants. The previous version used
        // hand-picked offsets that didn't actually match the header's
        // rendered height at size 40, which is what caused the header
        // text to overlap the first couple of settings rows on real
        // hardware. A compact header + a fixed-position tip zone near
        // the bottom (independent of list length) means this can't
        // silently drift out of sync again as things change.

        uint32_t y = SCREEN_MARGIN;

        Font_SetSize(22);
        Font_SetColor(255, 255, 255, 255);
        Font_Printf(SCREEN_MARGIN, y, "Moonlight Wii U %s -- Settings", VERSION_STRING);
        y += Font_GetLineHeight();

        Font_SetColor(140, 140, 210, 255);
        draw_divider(SCREEN_MARGIN, y);
        y += Font_GetLineHeight();

        Font_SetSize(12);
        Font_SetColor(180, 180, 180, 255);
        Font_Printf(SCREEN_MARGIN, y, "D-Pad Up/Down: move   Left/Right: change   "
                          "\ue000: edit text   \ue001: save & back   Minus (-): USB Ethernet adapter info");
        y += Font_GetLineHeight() + 6;

        // The settings list itself. Font size and spacing here are
        // intentionally tighter than the rest of the app -- with 12
        // items, this is the single densest screen, and the smaller
        // 854x480 canvas (see FONT_BUFFER_WIDTH) leaves much less room
        // to work with than the old 1920x1080 one did.
        Font_SetSize(15);
        uint32_t listStartY = y;
        uint32_t itemSpacing = Font_GetLineHeight() + 2;

        if (!pickingApp && !fetchingApps) {
          char line[192];
          for (int i = 0; i < SETTING_COUNT; i++) {
            settings_format(&config, i, line, sizeof(line));
            uint32_t rowY = listStartY + i * itemSpacing;

            if (i == selected) {
              Font_SetColor(255, 255, 0, 255);
              Font_Printf(SCREEN_MARGIN, rowY, "> %s", line);
            } else {
              Font_SetColor(200, 200, 200, 255);
              Font_Printf(SCREEN_MARGIN, rowY, "  %s", line);
            }
          }

          // Fixed reserved zone near the bottom of the canvas for the
          // bitrate tip, independent of how tall the list above ends up --
          // so this can never collide with the list even if item count or
          // spacing changes later.
          if (selected == SETTING_BITRATE) {
            int baseline = recommended_bitrate_kbps(config.stream.width, config.stream.height, config.stream.fps);
            bool tooHighForWifi = config.stream.bitrate > WIFI_SAFE_BITRATE_KBPS_MAX;

            uint32_t tipY = listStartY + SETTING_COUNT * itemSpacing + 8;
            Font_SetSize(11);

            // The warning replaces the baseline info rather than
            // stacking below it, so this block is always exactly 2
            // lines regardless of state -- a fixed, predictable height
            // that can never grow into the space below it. Appending a
            // second 2-line block on top of the first is exactly what
            // pushed this into the XBOX MODE banner before: the
            // reserved zone was only ever sized for the common case.
            if (tooHighForWifi) {
              Font_SetColor(255, 140, 0, 255);
              Font_Printf(SCREEN_MARGIN, tipY,
                         "This looks high for the built-in Wi-Fi -- if you're not on a LAN\n"
                         "adapter, expect drops. Try lowering this or going wired.");
            } else {
              Font_SetColor(150, 200, 255, 255);
              Font_Printf(SCREEN_MARGIN, tipY, "Tip: baseline for %dx%d@%d is ~%d kbps.\n"
                                   "Built-in Wi-Fi: stay under ~%d kbps. USB LAN adapter: up to ~%d kbps is usually fine.",
                                   config.stream.width, config.stream.height, config.stream.fps, baseline,
                                   WIFI_SAFE_BITRATE_KBPS_MAX, WIRED_SAFE_BITRATE_KBPS_MAX);
            }
          }

          // Same reserved bottom zone, reused for the resolution tip.
          // The GamePad's own screen is a fixed 854x480 panel -- asking
          // for anything higher forces an extra downscale step to fit
          // it, which is where a lot of the blur/small-text complaints
          // actually come from, not the app's own UI.
          if (selected == SETTING_RESOLUTION) {
            uint32_t tipY = listStartY + SETTING_COUNT * itemSpacing + 8;
            Font_SetSize(11);

            bool higherThanPanel = config.stream.width > 854 || config.stream.height > 480;
            if (higherThanPanel) {
              Font_SetColor(255, 140, 0, 255);
              Font_Printf(SCREEN_MARGIN, tipY,
                         "For text-heavy apps like Steam, Steam's own UI/display scale on the\n"
                         "PC is usually the bigger lever -- try that before lowering this.");
            } else {
              Font_SetColor(150, 200, 255, 255);
              Font_Printf(SCREEN_MARGIN, tipY, "Tip: the GamePad screen is a fixed 854x480 panel -- streaming at\n"
                                   "that exact resolution avoids an extra downscale step (sharper text/UI).");
            }
          }

          if (selected == SETTING_PACKETSIZE) {
            uint32_t tipY = listStartY + SETTING_COUNT * itemSpacing + 8;
            Font_SetSize(11);
            Font_SetColor(150, 200, 255, 255);
            Font_Printf(SCREEN_MARGIN, tipY, "Tip: this relates to your network's MTU, not video quality. The\n"
                                 "default (1392) fits standard Ethernet -- only lower it for VPNs/PPPoE.");
          }
        } else {
          // App picker: list of apps fetched from the host via the same
          // gs_applist() the stream-start code already uses to resolve
          // config.app to an ID -- so this always matches what the host
          // actually reports.
          Font_SetSize(14);
          Font_SetColor(180, 220, 255, 255);

          if (fetchingApps) {
            static const char* SPINNER_FRAMES[] = {"|", "/", "-", "\\"};
            uint64_t nowMs = (uint64_t) OSTicksToMilliseconds(OSGetTime());
            const char* spinner = SPINNER_FRAMES[(nowMs / 150) % 4];
            Font_Printf(SCREEN_MARGIN, listStartY, "%s Loading apps from host...  (\ue001 to cancel)", spinner);
          } else {
            Font_Print(SCREEN_MARGIN, listStartY, "Pick an app  (\ue000 select, \ue001 cancel)");

            uint32_t pickerY = listStartY + Font_GetLineHeight() + 9;
            Font_SetSize(18);
            uint32_t appRowSpacing = Font_GetLineHeight() + 3;
            for (int i = 0; i < appPickerCount; i++) {
              uint32_t rowY = pickerY + i * appRowSpacing;
              if (i == appPickerSelected) {
                Font_SetColor(255, 255, 0, 255);
                Font_Printf(SCREEN_MARGIN, rowY, "> %s", appPickerNames[i]);
              } else {
                Font_SetColor(200, 200, 200, 255);
                Font_Printf(SCREEN_MARGIN, rowY, "  %s", appPickerNames[i]);
              }
            }

            if (appPickerCount == 0) {
              Font_SetColor(255, 140, 0, 255);
              Font_Print(SCREEN_MARGIN, pickerY, "Host returned no apps -- press \ue001 to go back and type one instead.");
            }
          }
        }

        if (editingApp && kbdOpen) {
          draw_swap_warning();
          WHBGfxBeginRender();

          WHBGfxBeginRenderTV();
          WHBGfxClearColor(GX2_CLEAR_COLOR);
          Font_Draw();
          Keyboard_DrawTV();
          WHBGfxFinishRenderTV();

          WHBGfxBeginRenderDRC();
          WHBGfxClearColor(GX2_CLEAR_COLOR);
          Font_Draw();
          Keyboard_DrawDRC();
          WHBGfxFinishRenderDRC();

          WHBGfxFinishRender();

          bool okPressed = Keyboard_IsDone();
          bool cancelled = Keyboard_WasCancelled();
          if (okPressed || cancelled) {
            if (okPressed && Keyboard_GetText()[0] != '\0') {
              // config.app is never freed here -- it may point at the
              // "Steam" string literal default rather than heap memory,
              // so freeing it unconditionally isn't safe. The one-time
              // leak of the previous heap copy (if any) per edit is a
              // few bytes and not worth the bookkeeping to avoid.
              config.app = strdup(Keyboard_GetText());
            }
            Keyboard_Close();
            kbdOpen = false;
            editingApp = false;
          }

          break;
        }

        if (fetchingApps) {
          draw_swap_warning();
          draw_frame_with_background(&bgGradient, bgGradientLoaded, &panelImg, panelLoaded, 76, &logo, logoLoaded, &badgeImg, badgeLoaded);

          uint32_t btns = wiiu_input_buttons_triggered();
          if (btns & VPAD_BUTTON_B) {
            // Can't safely kill an OS thread that may be blocked inside
            // cURL/mbedTLS mid-request -- let it finish in the
            // background and reap it later (see
            // app_list_fetch_reap_if_abandoned, called once per frame
            // from the main loop) instead of leaving the UI stuck
            // waiting on it.
            fetchingApps = false;
            sAppListFetchAbandoned = true;
            message_buffer[0] = '\0';
            state = settingsReturnState;
            break;
          }

          if (app_list_fetch_poll()) {
            fetchingApps = false;
            if (appPickerCount > 0) {
              appPickerSelected = 0;
              pickingApp = true;
            } else {
              // Host reachable but returned nothing usable -- fall back
              // to typing rather than showing an empty picker.
              editingApp = true;
            }
          }

          break;
        }

        if (pickingApp) {
          draw_swap_warning();
          draw_frame_with_background(&bgGradient, bgGradientLoaded, &panelImg, panelLoaded, 76, &logo, logoLoaded, &badgeImg, badgeLoaded);

          uint32_t btns = wiiu_input_buttons_triggered();
          if (btns & VPAD_BUTTON_DOWN && appPickerCount > 0) {
            appPickerSelected = (appPickerSelected + 1) % appPickerCount;
          } else if (btns & VPAD_BUTTON_UP && appPickerCount > 0) {
            appPickerSelected = (appPickerSelected - 1 + appPickerCount) % appPickerCount;
          } else if (btns & VPAD_BUTTON_A && appPickerCount > 0) {
            config.app = strdup(appPickerNames[appPickerSelected]);
            pickingApp = false;
          } else if (btns & VPAD_BUTTON_B) {
            pickingApp = false;
          }

          break;
        }

        draw_branding_text();
        draw_swap_warning();

        // Manual TV/DRC sequencing (same reason the keyboard overlay
        // needs it above): the selected row's highlight bar has to be
        // drawn as a live GX2 quad behind that row's text, which means
        // it has to happen inside the actual render passes, not folded
        // into the simpler draw_frame_with_background() helper used by
        // the other menu screens.
        uint32_t selectedRowY = listStartY + selected * itemSpacing;
        float highlightY = (float) selectedRowY - 3.0f;
        float highlightH = (float) itemSpacing - 2.0f;

        WHBGfxBeginRender();

        WHBGfxBeginRenderTV();
        WHBGfxClearColor(GX2_CLEAR_COLOR);
        if (bgGradientLoaded) {
          Image_Draw(&bgGradient, 0.0f, 0.0f, (float) FONT_BUFFER_WIDTH, (float) FONT_BUFFER_HEIGHT);
        }
        if (panelLoaded) {
          Image_Draw(&panelImg, 0.0f, 0.0f, (float) FONT_BUFFER_WIDTH, 100.0f);
        }
        if (highlightLoaded) {
          Image_Draw(&highlightImg, 0.0f, highlightY, (float) FONT_BUFFER_WIDTH, highlightH);
        }
        draw_branding_icon(&logo, logoLoaded);
        draw_pending_badges(&badgeImg, badgeLoaded);
        Font_Draw();
        WHBGfxFinishRenderTV();

        WHBGfxBeginRenderDRC();
        WHBGfxClearColor(GX2_CLEAR_COLOR);
        if (bgGradientLoaded) {
          Image_Draw(&bgGradient, 0.0f, 0.0f, (float) FONT_BUFFER_WIDTH, (float) FONT_BUFFER_HEIGHT);
        }
        if (panelLoaded) {
          Image_Draw(&panelImg, 0.0f, 0.0f, (float) FONT_BUFFER_WIDTH, 100.0f);
        }
        if (highlightLoaded) {
          Image_Draw(&highlightImg, 0.0f, highlightY, (float) FONT_BUFFER_WIDTH, highlightH);
        }
        draw_branding_icon(&logo, logoLoaded);
        draw_pending_badges(&badgeImg, badgeLoaded);
        Font_Draw();
        WHBGfxFinishRenderDRC();

        WHBGfxFinishRender();

        uint32_t btns = wiiu_input_buttons_triggered();
        if (btns & VPAD_BUTTON_DOWN) {
          selected = (selected + 1) % SETTING_COUNT;
        } else if (btns & VPAD_BUTTON_UP) {
          selected = (selected - 1 + SETTING_COUNT) % SETTING_COUNT;
        } else if (btns & VPAD_BUTTON_RIGHT) {
          settings_adjust(&config, selected, 1);
        } else if (btns & VPAD_BUTTON_LEFT) {
          settings_adjust(&config, selected, -1);
        } else if (btns & VPAD_BUTTON_A) {
          if (selected == SETTING_APP) {
            if (settingsReturnState == STATE_CONNECTED) {
              fetchingApps = app_list_fetch_start(client, &server);
              if (!fetchingApps) {
                // Couldn't even start the fetch (e.g. out of memory for
                // the thread stack) -- fall back to typing.
                editingApp = true;
              }
            } else {
              // Not connected to a host yet, so there's nothing to
              // query -- fall back to typing.
              editingApp = true;
            }
          }
        } else if (btns & VPAD_BUTTON_B) {
          config_save_settings(&config);
          message_buffer[0] = '\0';
          state = settingsReturnState;
        } else if (btns & VPAD_BUTTON_MINUS) {
          state = STATE_ETHERNET_INFO;
        }

        break;
      }
      case STATE_HELP: {
        Font_Clear();
        reset_pending_badges();

        uint32_t y = SCREEN_MARGIN;
        Font_SetSize(22);
        Font_SetColor(255, 255, 255, 255);
        Font_Printf(SCREEN_MARGIN, y, "Moonlight Wii U %s -- Help & Shortcuts", VERSION_STRING);
        y += Font_GetLineHeight();

        Font_SetColor(140, 140, 210, 255);
        draw_divider(SCREEN_MARGIN, y);
        y += Font_GetLineHeight() + 9;

        Font_SetSize(17);
        Font_SetColor(255, 255, 0, 255);
        Font_Print(SCREEN_MARGIN, y, "While streaming");
        y += Font_GetLineHeight() + 4;

        Font_SetSize(15);
        Font_SetColor(220, 220, 220, 255);
        Font_Printf(SCREEN_MARGIN, y, "Hold HOME for 3 seconds to end the stream and return here.\n"
                          "A quick tap of HOME instead sends Guide/Xbox-Home to the game.\n"
                          "The GamePad touchscreen acts as a trackpad for mouse input.");
        y += Font_GetLineHeight() * 3 + 15;

        Font_SetSize(17);
        Font_SetColor(255, 255, 0, 255);
        Font_Print(SCREEN_MARGIN, y, "In the menus");
        y += Font_GetLineHeight() + 4;

        Font_SetSize(15);
        Font_SetColor(220, 220, 220, 255);
        Font_Print(SCREEN_MARGIN, y, "\ue000  Connect / start streaming / confirm");
        y += Font_GetLineHeight();
        Font_Print(SCREEN_MARGIN, y, "\ue001  Go back / cancel (same on every screen, no exceptions)");
        y += Font_GetLineHeight();

        uint32_t badgeW = draw_button_badge(SCREEN_MARGIN, y, 'X');
        Font_Print(SCREEN_MARGIN + badgeW + 2, y, "Open settings");
        y += Font_GetLineHeight();

        badgeW = draw_button_badge(SCREEN_MARGIN, y, 'Y');
        Font_Print(SCREEN_MARGIN + badgeW + 2, y, "Change the server address");
        y += Font_GetLineHeight();

        Font_Print(SCREEN_MARGIN, y, "D-Pad  Navigate menus and the settings list");
        y += Font_GetLineHeight();
        Font_Print(SCREEN_MARGIN, y, "Minus (-)  Open this help screen, or the USB Ethernet info screen");
        y += Font_GetLineHeight();
        Font_Print(SCREEN_MARGIN, y, "           from Settings");
        y += Font_GetLineHeight();
        Font_Print(SCREEN_MARGIN, y, "Plus (+)  Pair with host (Connected screen only)");

        // The persistent "XBOX MODE ACTIVE" banner (draw_swap_warning,
        // below) now shows on every screen including this one, so the
        // longer explanatory note that used to live here is redundant
        // -- and removing it also buys back real margin against the
        // canvas's actual height instead of assuming there was room.
        draw_swap_warning();
        draw_branding_text();
        draw_frame_with_background(&bgGradient, bgGradientLoaded, &panelImg, panelLoaded, 76, &logo, logoLoaded, &badgeImg, badgeLoaded);

        uint32_t btns = wiiu_input_buttons_triggered();
        if (btns & VPAD_BUTTON_B) {
          state = helpReturnState;
        }

        break;
      }
      case STATE_ETHERNET_INFO: {
        Font_Clear();
        reset_pending_badges();

        uint32_t y = SCREEN_MARGIN;
        Font_SetSize(22);
        Font_SetColor(255, 255, 255, 255);
        Font_Print(SCREEN_MARGIN, y, "USB Ethernet Adapter Compatibility");
        y += Font_GetLineHeight();

        Font_SetColor(140, 140, 210, 255);
        draw_divider(SCREEN_MARGIN, y);
        y += Font_GetLineHeight() + 9;

        Font_SetSize(13);
        Font_SetColor(220, 220, 220, 255);
        Font_Printf(SCREEN_MARGIN, y,
          "Wi-Fi is the biggest cause of dropped streams on this console (see\n"
          "the Bitrate tip) -- going wired via USB fixes that.");
        y += Font_GetLineHeight() * 2 + 11;

        Font_SetColor(255, 255, 0, 255);
        Font_Print(SCREEN_MARGIN, y, "What to look for");
        y += Font_GetLineHeight() + 4;

        Font_SetColor(220, 220, 220, 255);
        Font_Printf(SCREEN_MARGIN, y,
          "The official Nintendo adapter (RVL-015, shared with Wii/Switch) is\n"
          "long discontinued but still turns up secondhand. It's built on an\n"
          "ASIX AX88772-family chipset -- and that chipset is what actually\n"
          "matters: third-party adapters using the SAME AX88772/AX88772A chip\n"
          "generally work fine too. Adapters on other chipsets (Realtek is the\n"
          "common one) are frequently not detected at all.");
        y += Font_GetLineHeight() * 6 + 11;

        Font_SetColor(255, 255, 0, 255);
        Font_Print(SCREEN_MARGIN, y, "Practical notes");
        y += Font_GetLineHeight() + 4;

        Font_SetColor(220, 220, 220, 255);
        Font_Printf(SCREEN_MARGIN, y,
          "- Tops out at 10/100 Mbps -- no Gigabit option works here.\n"
          "- Plug directly into the console, not through a USB hub.\n"
          "- Check for \"AX88772\" in reviews/listings before buying.");

        draw_swap_warning();
        draw_branding_text();
        draw_frame_with_background(&bgGradient, bgGradientLoaded, &panelImg, panelLoaded, 76, &logo, logoLoaded, &badgeImg, badgeLoaded);

        uint32_t btns = wiiu_input_buttons_triggered();
        if (btns & VPAD_BUTTON_B) {
          state = STATE_SETTINGS;
        }

        break;
      }
      case STATE_GLYPH_DEBUG: {
        Font_Clear();
        reset_pending_badges();

        uint32_t y = SCREEN_MARGIN;
        Font_SetSize(22);
        Font_SetColor(255, 255, 255, 255);
        Font_Print(SCREEN_MARGIN, y, "Button Glyph Debug");
        y += Font_GetLineHeight();

        Font_SetColor(140, 140, 210, 255);
        draw_divider(SCREEN_MARGIN, y);
        y += Font_GetLineHeight() + 4;

        Font_SetSize(11);
        Font_SetColor(200, 200, 200, 255);
        Font_Printf(SCREEN_MARGIN, y,
          "Raw codepoints from the system font -- some may show blank or wrong. Tell me\n"
          "which number matches which real button (or \"blank\"), and I'll wire up the real ones.");
        y += Font_GetLineHeight() * 2 + 10;

        // Two rows of eight, covering \ue000-\ue00F, exactly as
        // requested -- A/B (\ue000/\ue001, cells 0 and 1) are already
        // confirmed correct on hardware and included as a reference
        // point for comparison against the unknown ones.
        const int cols = 8;
        const int cellCount = 16;
        uint32_t gridTop = y;
        uint32_t colWidth = (FONT_BUFFER_WIDTH - 2 * SCREEN_MARGIN) / cols;
        uint32_t rowHeight = 65;

        for (int i = 0; i < cellCount; i++) {
          int col = i % cols;
          int row = i / cols;
          uint32_t cellX = SCREEN_MARGIN + col * colWidth;
          uint32_t cellY = gridTop + row * rowHeight;

          char glyph[4];
          // Codepoints \ue000-\ue00F all encode as 3-byte UTF-8
          // sequences (EE 80-83 xx), built directly rather than via a
          // \u escape since the codepoint here is a loop variable, not
          // a compile-time literal.
          int cp = 0xE000 + i;
          glyph[0] = (char) (0xE0 | ((cp >> 12) & 0x0F));
          glyph[1] = (char) (0x80 | ((cp >> 6) & 0x3F));
          glyph[2] = (char) (0x80 | (cp & 0x3F));
          glyph[3] = '\0';

          Font_SetSize(24);
          Font_SetColor(255, 255, 0, 255);
          Font_Print(cellX, cellY, glyph);

          Font_SetSize(11);
          Font_SetColor(180, 180, 220, 255);
          Font_Printf(cellX, cellY + 30, "#%d", i);
        }

        Font_SetSize(12);
        Font_SetColor(160, 160, 160, 255);
        Font_Print(SCREEN_MARGIN, FONT_BUFFER_HEIGHT - SCREEN_MARGIN - (int) Font_GetLineHeight(),
                   "Press \ue001 to go back");

        draw_swap_warning();
        draw_branding_text();
        draw_frame_with_background(&bgGradient, bgGradientLoaded, &panelImg, panelLoaded, 76, &logo, logoLoaded, &badgeImg, badgeLoaded);

        uint32_t btns = wiiu_input_buttons_triggered();
        if (btns & VPAD_BUTTON_B) {
          state = glyphDebugReturnState;
        }

        break;
      }
      case STATE_STREAMING: {
        wiiu_stream_draw();
        break;
      }
      case STATE_STOP_STREAM: {
        stop_input_thread();
        LiStopConnection();

        if (config.quitappafter) {
          if (config.debug_level > 0)
            printf("Sending app quit request ...\n");
          gs_quit_app(client, &server);
        }

        wiiu_proc_set_home_enabled(1);

        // Back from a real streaming session -- bring the branding
        // assets back now, whether we're headed to the menu or into an
        // auto-reconnect attempt (which will unload them again itself
        // via STATE_START_STREAM if the reconnect succeeds).
        if (!logoLoaded) {
          logoLoaded = Image_Load(&logo, "/vol/content/logo.png");
        }
        if (!bgGradientLoaded) {
          bgGradientLoaded = Image_Load(&bgGradient, "/vol/content/bg_gradient.png");
        }
        if (!panelLoaded) {
          panelLoaded = Image_Load(&panelImg, "/vol/content/panel.png");
        }
        if (!highlightLoaded) {
          highlightLoaded = Image_Load(&highlightImg, "/vol/content/highlight.png");
        }
        if (!badgeLoaded) {
          badgeLoaded = Image_Load(&badgeImg, "/vol/content/badge.png");
        }

        if (pending_auto_reconnect) {
          state = STATE_RECONNECTING;
        } else {
          state = STATE_DISCONNECTED;
        }
        break;
      }
      case STATE_RECONNECTING: {
        int attemptsUsed = AUTO_RECONNECT_MAX_ATTEMPTS - reconnect_attempts_remaining;

        Font_Clear();
        Font_SetSize(24);
        Font_SetColor(255, 165, 0, 255);
        uint32_t y = SCREEN_MARGIN;
        Font_Printf(SCREEN_MARGIN, y, "Moonlight Wii U %s", VERSION_STRING);
        y += Font_GetLineHeight();
        draw_divider(SCREEN_MARGIN, y);
        y += Font_GetLineHeight() + 4;
        Font_Printf(SCREEN_MARGIN, y, "Connection lost. Reconnecting to %s...\n"
                           "Attempt %d of %d\n"
                           "Press \ue001 to cancel", config.address,
                           attemptsUsed, AUTO_RECONNECT_MAX_ATTEMPTS);
        draw_swap_warning();
        Font_Draw_TVDRC();

        uint32_t btns = wiiu_input_buttons_triggered();
        if (btns & VPAD_BUTTON_B) {
          pending_auto_reconnect = 0;
          message_buffer[0] = '\0';
          state = STATE_DISCONNECTED;
          break;
        }

        uint64_t now = (uint64_t) OSTicksToMilliseconds(OSGetTime());
        if (now >= reconnect_deadline_ms) {
          pending_auto_reconnect = 0;
          reconnect_stream_after_connect = 1;
          state = STATE_CONNECTING;
        }
        break;
      }
    }
  }

  if (logoLoaded) {
    Image_Free(&logo);
  }
  if (bgGradientLoaded) {
    Image_Free(&bgGradient);
  }
  if (panelLoaded) {
    Image_Free(&panelImg);
  }
  if (highlightLoaded) {
    Image_Free(&highlightImg);
  }
  if (badgeLoaded) {
    Image_Free(&badgeImg);
  }
  Image_Deinit();

  Font_Deinit();

  wiiu_stream_fini();

  wiiu_net_shutdown();

  SDL_QuitSubSystem(SDL_INIT_AUDIO);

  WHBGfxShutdown();

  wiiu_proc_shutdown();

  return 0;
}
