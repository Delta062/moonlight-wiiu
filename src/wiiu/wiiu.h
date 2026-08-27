#pragma once

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#define VERSION_STRING "v1.6"

enum {
  STATE_INVALID,
  STATE_DISCONNECTED,
  STATE_CONNECTING,
  STATE_CONNECTED,
  STATE_PAIRING,
  STATE_START_STREAM,
  STATE_STOP_STREAM,
  STATE_STREAMING,
  STATE_ENTER_IP,
  STATE_RECONNECTING,
  STATE_SETTINGS,
  STATE_HELP,
  STATE_ETHERNET_INFO,
  STATE_GLYPH_DEBUG,
};

// Automatic reconnect on transient stream failures (see _connection.c and
// main.c's STATE_STOP_STREAM/STATE_RECONNECTING). A few short-delay retries
// recover a dropped stream on its own instead of dumping the user back to
// the menu every time the Wii U's Wi-Fi hiccups.
#define AUTO_RECONNECT_MAX_ATTEMPTS 3
#define AUTO_RECONNECT_DELAY_MS 2000

// Consistent margin from every screen edge -- title/header content,
// the branding footer, and the status/swap-warning footer all anchor
// to this same value so the whole UI reads as one deliberate layout
// instead of a collection of screens each guessing their own numbers.
// Scaled down to match the 854x480 canvas (see FONT_BUFFER_WIDTH in
// font.h) -- roughly the same proportion of the screen as before.
// Bumped from an initial 20 to 24 after real-hardware testing showed
// it read as too tight, especially at the top -- verified against
// every screen's actual content height afterward (see main.c) rather
// than just picking a bigger number and hoping.
#define SCREEN_MARGIN 24

#include <Limelight.h>
#include <stdint.h>
#include <stdbool.h>
#include "font.h"
#include "../config.h"

#include <gx2/texture.h>

extern int state;
extern int is_error;
extern char message_buffer[1024];

extern int pending_auto_reconnect;
extern int reconnect_attempts_remaining;
extern uint64_t reconnect_deadline_ms;

// Shared with config.c/input.c so both the settings UI and the config file
// parser can read/write the same live values.
extern int disable_gamepad;
extern int swap_ab;
extern int swap_xy;
extern mouse_modes mouse_mode;

#define FRAME_BUFFER 12

void wiiu_stream_init(uint32_t width, uint32_t height);
void wiiu_stream_draw(void);
void wiiu_stream_fini(void);
void wiiu_setup_renderstate(void);

#define NUM_BUFFERS 2
#define MAX_QUEUEMESSAGES 16

typedef struct {
  GX2Texture yTex;
  GX2Texture uvTex;
} yuv_texture_t;

void* get_frame(void);
void add_frame(yuv_texture_t* msg);

extern uint32_t nextFrame;

extern AUDIO_RENDERER_CALLBACKS audio_callbacks_wiiu;
extern DECODER_RENDERER_CALLBACKS decoder_callbacks_wiiu;

// input
void wiiu_input_init(void);
void wiiu_input_update(void); // this is only relevant while streaming
uint32_t wiiu_input_num_controllers(void);
uint32_t wiiu_input_buttons_triggered(void); // only really used for the menu
void start_input_thread(void);
void stop_input_thread(void);

// proc
void wiiu_proc_init(void);
void wiiu_proc_shutdown(void);
void wiiu_proc_register_home_callback(void);
int wiiu_proc_running(void);
void wiiu_proc_stop_running(void);
void wiiu_proc_set_home_enabled(int enabled);

// net
void wiiu_net_init(void);
void wiiu_net_shutdown(void);
