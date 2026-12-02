// The one OS window a Canvas or Scene process opens, asked of SDL directly.
//
// raylib keeps its own copy of the fullscreen state, a flag only its own
// ToggleFullscreen() flips. A window the OS takes fullscreen — macOS's green
// button or Window > Enter Full Screen (Ctrl+Cmd+F), a Linux window manager's
// key — reads as windowed to IsWindowFullscreen(), and the next toggle asks
// for the state the window is already in. SDL hears the OS's events, so both
// backends ask it instead, here.
//
// raylib's GetWindowHandle() returns the platform window (an NSWindow* on
// macOS), not the SDL_Window*, so the window comes from SDL's own list.
#pragma once

#include <SDL3/SDL_keyboard.h>
#include <SDL3/SDL_video.h>

namespace culebra::os_window {

// The process's window, or nullptr while there is none (or not exactly one).
inline SDL_Window* the() {
  int count = 0;
  SDL_Window** windows = SDL_GetWindows(&count);
  if (windows == nullptr) return nullptr;
  SDL_Window* w = count == 1 ? windows[0] : nullptr;
  SDL_free(windows);
  return w;
}

// `w` is the() unless a caller already has it (the lookup lists SDL's windows).
inline bool fullscreen(SDL_Window* w = the()) {
  return w != nullptr && (SDL_GetWindowFlags(w) & SDL_WINDOW_FULLSCREEN) != 0;
}

// Waits for the OS to finish the change (macOS animates into its own Space),
// so the next fullscreen() reads the new state and a second toggle in quick
// succession undoes the first rather than repeating it.
inline void set_fullscreen(bool on, SDL_Window* w = the()) {
  if (w == nullptr || on == fullscreen(w)) return;
  SDL_SetWindowFullscreen(w, on);
  SDL_SyncWindow(w);
}

// The pixel density of the display the window is on now (2 on a Retina panel),
// read off its current mode rather than the window: a window that did not ask
// for high pixel density has a drawable of one pixel a point, and the OS
// scales it up by this much. 1 when there is no window or SDL cannot tell.
inline float display_pixel_density(SDL_Window* w = the()) {
  if (w == nullptr) return 1.0f;
  const SDL_DisplayMode* mode = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(w));
  return mode != nullptr && mode->pixel_density > 0.0f ? mode->pixel_density : 1.0f;
}

// raylib's SDL backend starts text input on every window it opens, which
// routes a held key through the platform's compose/IME (macOS's press-and-hold
// accent picker, a CJK candidate window). A binding that only polls keys turns
// it off after InitWindow, and one that reads typed text turns it back on when
// asked; the() needs no focus, which the window may not have yet.
inline void stop_text_input(SDL_Window* w = the()) {
  if (w != nullptr) SDL_StopTextInput(w);
}

inline void start_text_input(SDL_Window* w = the()) {
  if (w != nullptr) SDL_StartTextInput(w);
}

}  // namespace culebra::os_window
