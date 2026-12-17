/* Dear ImGui settings overlay & start screen (settings_overlay.cpp).
 * Replaces the standalone launcher window with an in-window start screen and an in-game F1 overlay. */
#pragma once
#include <SDL3/SDL.h>

#ifdef __cplusplus
extern "C" {
#endif

int rt_settings_overlay_init(SDL_Window *win, SDL_GLContext ctx);
void rt_settings_overlay_shutdown(void);

/* Run the start screen inside the game window before loading the game.
 * Returns 1 if the player clicked Play, 0 if they quit. */
int rt_settings_overlay_boot(SDL_Window *win);

/* Start a non-blocking GitHub release check (used when the start screen is skipped). */
void rt_settings_overlay_start_update_check(void);

/* In-game F1 overlay. */
void rt_settings_overlay_toggle(void);
int rt_settings_overlay_open(void);
int rt_settings_overlay_event(const SDL_Event *ev);
int rt_settings_overlay_take_closed(void);
int rt_settings_overlay_quit_requested(void);
int rt_settings_overlay_restart_requested(void);

/* Draw the overlay (if open) and any corner update toast. Call right before SDL_GL_SwapWindow. */
void rt_settings_overlay_draw(int win_w, int win_h);

#ifdef __cplusplus
}
#endif
