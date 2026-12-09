#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct ANativeWindow;

// Generic input event types for reusable Android shell -> native game bridge.
typedef enum GameInputType {
    GAME_INPUT_KEY_DOWN = 1,
    GAME_INPUT_KEY_UP = 2,
    GAME_INPUT_MOUSE_MOVE = 3,
    GAME_INPUT_MOUSE_BUTTON = 4,
    GAME_INPUT_GAMEPAD_STATE = 5
} GameInputType;

typedef struct GameInputEvent {
    int32_t type;
    int32_t code;       // Android/Win32 keycode or mouse button
    float x;            // Mouse delta/pos or left stick X [-1, 1]
    float y;            // Mouse delta/pos or left stick Y [-1, 1]
    float rx;           // Right stick X [-1, 1]
    float ry;           // Right stick Y [-1, 1]
    uint32_t buttons;   // XInput bitmask or modifier flags
    uint8_t lt;         // Left trigger [0..255]
    uint8_t rt;         // Right trigger [0..255]
} GameInputEvent;

// 4-hook C ABI bridge: keeps the Android APK shell plug-and-play reusable across ports.
int32_t Game_Init(struct ANativeWindow* window,
                  const char* asset_root,
                  const char* vulkan_driver_path,
                  uint32_t width,
                  uint32_t height);

void Game_TickFrame(double delta_seconds);

void Game_OnInputEvent(const GameInputEvent* event);

void Game_Shutdown(void);

#ifdef __cplusplus
}
#endif
