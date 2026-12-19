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

#include <SDL3/SDL_events.h>
#include <SDL3/SDL_init.h>
#include <SDL3/SDL_keyboard.h>
#include <SDL3/SDL_video.h>

#include <cstdint>
#include <mutex>
#include <string>
#include <utility>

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

// The screen a window would open on, before there is one.
struct Screen {
  // how much larger the OS asks programs to draw than a point: Windows' and
  // X11's scale setting (1.75 at 175%); 1 where the OS scales points itself
  // (macOS, Wayland) or nothing is scaled
  double scale = 1;
  // what the taskbar, the menu bar and the dock leave of it, points
  int64_t width = 0, height = 0;
};

// All as they are above when SDL has no display.
inline Screen primary_screen() {
  Screen s;
  if (!SDL_InitSubSystem(SDL_INIT_VIDEO)) return s;
  SDL_DisplayID id = SDL_GetPrimaryDisplay();
  if (float scale = SDL_GetDisplayContentScale(id); scale > 0.0f) s.scale = scale;
  if (SDL_Rect r; SDL_GetDisplayUsableBounds(id, &r)) {
    s.width = r.w;
    s.height = r.h;
  }
  SDL_QuitSubSystem(SDL_INIT_VIDEO);
  return s;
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

// The text the platform's text input delivers, whole. SDL3 sends a commit (an
// IME's word, a dead key and the letter after it) as one event, of which
// raylib's GetCharPressed keeps the first character only; a watch on SDL's
// events sees each string as it is queued. The window's opener calls watch()
// once it is up and unwatch() before it closes; take() hands over what came
// since the last take, as present() pumps the events.
class TypedText {
 public:
  void watch() {
    if (!watching_) watching_ = SDL_AddEventWatch(&TypedText::seen, this);
  }
  void unwatch() {
    if (!watching_) return;
    SDL_RemoveEventWatch(&TypedText::seen, this);
    watching_ = false;
    take();
  }
  std::string take() {
    std::lock_guard lock(m_);
    return std::exchange(pending_, {});
  }

 private:
  // Bounded for a program that never takes; a string is kept whole or not at
  // all, so a UTF-8 sequence is never cut.
  static constexpr size_t kCap = 4096;
  static bool SDLCALL seen(void* self, SDL_Event* e) {
    if (e->type == SDL_EVENT_TEXT_INPUT && e->text.text != nullptr) {
      auto* t = static_cast<TypedText*>(self);
      std::lock_guard lock(t->m_);
      if (t->pending_.size() < kCap) t->pending_ += e->text.text;
    }
    return true;
  }
  std::mutex m_;  // SDL may queue an event off the main thread
  std::string pending_;
  bool watching_ = false;
};

// The process's one: there is one window to type into.
inline TypedText& typed_text() {
  static TypedText t;
  return t;
}

}  // namespace culebra::os_window
