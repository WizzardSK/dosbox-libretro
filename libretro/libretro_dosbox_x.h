/* What DOSBox-X calls in the libretro core (libretro/libretro.cpp) */
#ifndef LIBRETRO_DOSBOX_X_H
#define LIBRETRO_DOSBOX_X_H

#ifdef __LIBRETRO__
struct SDL_Surface;

/* back to the frontend: a frame's worth of emulated time has run */
void libretro_yield(void);
/* the milliseconds of emulated time the next frame runs */
unsigned libretro_frame_ms(void);
/* DOSBox-X has drawn a frame into this surface */
void libretro_present(SDL_Surface *surface);
/* the frontend asked for a reset since the last call (cleared) */
bool libretro_reset_requested(void);
/* DOSBox-X has stopped on an error (E_Exit): never returns */
#ifdef __cplusplus
[[noreturn]]
#endif
void libretro_emu_exit(const char *why);
#endif

#endif
