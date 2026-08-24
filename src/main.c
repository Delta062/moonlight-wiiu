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
#include <whb/gfx.h>
#include <vpad/input.h>
#include <coreinit/time.h>

#ifdef DEBUG
void Debug_Init();
#endif

#define SCREEN_BAR "\u2501\u2501\u2501\u2501\u2501\u2501\u2501\u2501\u2501\u2501\u2501" \
  "\u2501\u2501\u2501\u2501\u2501\u2501\u2501\u2501\u2501\u2501\u2501\u2501\u2501\u2501" \
  "\u2501\u2501\u2501\u2501\u2501\u2501\u2501\u2501\u2501\u2501\u2501\u2501\u2501\n"

int state = STATE_INVALID;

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
  SETTING_SWAP_BUTTONS,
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
    case SETTING_SWAP_BUTTONS:
      swap_buttons = !swap_buttons;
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
    case SETTING_SWAP_BUTTONS:
      snprintf(buf, bufSize, "Swap A/B and X/Y (Xbox layout): %s", swap_buttons ? "On" : "Off");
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

  Font_SetSize(50);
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
    
    // automatically connect on first launch
    state = STATE_CONNECTING;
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
  while (wiiu_proc_running()) {
    switch (state) {
      case STATE_INVALID: {
        Font_Draw_TVDRC();
        break;
      }
      case STATE_DISCONNECTED: {
        Font_Clear();
        Font_SetSize(50);
        Font_SetColor(255, 255, 255, 255);

        Font_Printf(8, 58, "Moonlight Wii U %s (Disconnected)\n"
                           SCREEN_BAR
                           "Press \ue000 to connect to %s\n"
                           "Press \ue003 to change the server address\n"
                           "Press \ue002 for settings", VERSION_STRING, config.address);

        if (is_error) {
          Font_SetColor(255, 0, 0, 255);
        }
        else {
          Font_SetColor(0, 255, 0, 255);
        }
        Font_SetSize(50);
        Font_Print(8, 400, message_buffer);

        Font_Draw_TVDRC();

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
        }
        break;
      }
      case STATE_CONNECTING: {
        printf("Connecting to %s...\n", config.address);

        Font_Clear();
        Font_SetSize(50);
        Font_SetColor(255, 255, 255, 255);

        Font_Printf(8, 58, "Connecting to %s...\n", config.address);
        Font_Draw_TVDRC();

        int ret;
        if ((ret = gs_get_status(client, &server, config.address, config.unsupported)) == GS_OUT_OF_MEMORY) {
          fprintf(stderr, "Not enough memory\n");
          sprintf(message_buffer, "Not enough memory\n");
          is_error = 1;
          state = STATE_DISCONNECTED;
          break;
        } else if (ret == GS_ERROR) {
          fprintf(stderr, "Gamestream error: %s\n", gs_get_error_message());
          sprintf(message_buffer, "Gamestream error:\n%s\n", gs_get_error_message());
          is_error = 1;
          state = STATE_DISCONNECTED;
          break;
        } else if (ret == GS_INVALID) {
          fprintf(stderr, "Invalid data received from server: %s\n", gs_get_error_message());
          sprintf(message_buffer, "Invalid data received from server:\n%s\n", gs_get_error_message());
          is_error = 1;
          state = STATE_DISCONNECTED;
          break;
        } else if (ret == GS_UNSUPPORTED_VERSION) {
          fprintf(stderr, "Unsupported version: %s\n", gs_get_error_message());
          sprintf(message_buffer, "Unsupported version:\n%s\n", gs_get_error_message());
          is_error = 1;
          state = STATE_DISCONNECTED;
          break;
        } else if (ret != GS_OK) {
          fprintf(stderr, "Can't connect to server %s\n", config.address);
          sprintf(message_buffer, "Can't connect to server\n");
          is_error = 1;
          state = STATE_DISCONNECTED;
          break;
        }

        if (config.debug_level > 0) {
          printf("NVIDIA %s, GFE %s (%s, %s)\n", server.gpuType, server.serverInfo.serverInfoGfeVersion, server.gsVersion, server.serverInfo.serverInfoAppVersion);
          printf("Server codec flags: 0x%x\n", server.serverInfo.serverCodecModeSupport);
        }

        if (autostream || reconnect_stream_after_connect) {
          reconnect_stream_after_connect = 0;
          state = STATE_START_STREAM;
          break;
        }

        state = STATE_CONNECTED;
        break;
      }
      case STATE_CONNECTED: {
        Font_Clear();
        Font_SetSize(50);
        Font_SetColor(255, 255, 255, 255);

        Font_Printf(8, 58, "Moonlight Wii U %s (Connected to %s)\n"
                           SCREEN_BAR
                           "Press \ue000 to stream\nPress \ue001 to pair\n"
                           "Press \ue003 to change the server address\n"
                           "Press \ue002 for settings", VERSION_STRING, config.address);

        if (is_error) {
          Font_SetColor(255, 0, 0, 255);
        }
        else {
          Font_SetColor(0, 255, 0, 255);
        }
        Font_SetSize(50);
        Font_Print(8, 400, message_buffer);
        Font_Draw_TVDRC();

        uint32_t btns = wiiu_input_buttons_triggered();
        if (btns & VPAD_BUTTON_A) {
          message_buffer[0] = '\0';
          state = STATE_START_STREAM;
        } else if (btns & VPAD_BUTTON_B) {
          message_buffer[0] = '\0';
          state = STATE_PAIRING;
        } else if (btns & VPAD_BUTTON_Y) {
          message_buffer[0] = '\0';
          state = STATE_ENTER_IP;
        } else if (btns & VPAD_BUTTON_X) {
          settingsReturnState = STATE_CONNECTED;
          state = STATE_SETTINGS;
        }
        break;
      }
      case STATE_PAIRING: {
        char pin[5];
        sprintf(pin, "%d%d%d%d", (unsigned)random() % 10, (unsigned)random() % 10, (unsigned)random() % 10, (unsigned)random() % 10);
        printf("Please enter the following PIN on the target PC: %s\n", pin);
        Font_Clear();
        Font_SetSize(50);
        Font_SetColor(255, 255, 255, 255);
        Font_Printf(8, 58, "Please enter the following PIN on the target PC:\n%s\n", pin);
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
        Font_Clear();
        Font_SetSize(50);
        Font_SetColor(255, 255, 255, 255);

        Font_Print(8, 58, "Starting stream...");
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
        Font_SetSize(50);
        Font_SetColor(255, 255, 255, 255);
        Font_Printf(8, 58, "Moonlight Wii U %s\n"
                           SCREEN_BAR
                           "Enter your Sunshine/GFE PC's IP address or hostname.\n"
                           "Press \ue001 to cancel.", VERSION_STRING);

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
        Font_SetSize(40);
        Font_SetColor(255, 255, 255, 255);
        Font_Printf(8, 40, "Moonlight Wii U %s -- Settings\n"
                           SCREEN_BAR
                           "D-Pad Up/Down: move   Left/Right: change\n"
                           "\ue000: edit text field   \ue001: save & back",
                           VERSION_STRING);

        char line[192];
        for (int i = 0; i < SETTING_COUNT; i++) {
          settings_format(&config, i, line, sizeof(line));

          if (i == selected) {
            Font_SetColor(255, 255, 0, 255);
            Font_Printf(8, 130 + i * 34, "> %s", line);
          } else {
            Font_SetColor(200, 200, 200, 255);
            Font_Printf(8, 130 + i * 34, "  %s", line);
          }
        }

        if (selected == SETTING_BITRATE) {
          int baseline = recommended_bitrate_kbps(config.stream.width, config.stream.height, config.stream.fps);
          bool tooHighForWifi = config.stream.bitrate > WIFI_SAFE_BITRATE_KBPS_MAX;

          int tipY = 130 + SETTING_COUNT * 34 + 20;
          Font_SetSize(28);
          Font_SetColor(150, 200, 255, 255);
          Font_Printf(8, tipY, "Tip: baseline for %dx%d@%d is ~%d kbps.\n"
                               "Built-in Wi-Fi: stay under ~%d kbps. USB LAN adapter: up to ~%d kbps is usually fine.",
                               config.stream.width, config.stream.height, config.stream.fps, baseline,
                               WIFI_SAFE_BITRATE_KBPS_MAX, WIRED_SAFE_BITRATE_KBPS_MAX);

          if (tooHighForWifi) {
            Font_SetColor(255, 140, 0, 255);
            Font_Printf(8, tipY + 60, "This looks high for the built-in Wi-Fi -- if you're not on a LAN\n"
                                      "adapter, expect drops. Try lowering this or going wired.");
          }

          Font_SetSize(40);
        }

        if (editingApp && kbdOpen) {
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

        Font_Draw_TVDRC();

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
            editingApp = true;
          }
        } else if (btns & VPAD_BUTTON_B) {
          config_save_settings(&config);
          message_buffer[0] = '\0';
          state = settingsReturnState;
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
        Font_SetSize(50);
        Font_SetColor(255, 165, 0, 255);
        Font_Printf(8, 58, "Moonlight Wii U %s\n"
                           SCREEN_BAR
                           "Connection lost. Reconnecting to %s...\n"
                           "Attempt %d of %d\n"
                           "Press \ue001 to cancel", VERSION_STRING, config.address,
                           attemptsUsed, AUTO_RECONNECT_MAX_ATTEMPTS);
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

  Font_Deinit();

  wiiu_stream_fini();

  wiiu_net_shutdown();

  SDL_QuitSubSystem(SDL_INIT_AUDIO);

  WHBGfxShutdown();

  wiiu_proc_shutdown();

  return 0;
}
