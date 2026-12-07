#ifndef SNDH_PLAYER_H
#define SNDH_PLAYER_H

#include <exec/types.h>

#define SNDH_PLAYER_VERSION "0.19"

#ifdef __cplusplus
extern "C" {
#endif

struct PaulaObserver {
    void *context;
    ULONG wake_mask;
    BOOL (*poll)(void *context);
    void (*samples)(void *context, const signed char *block, unsigned stride, unsigned channels);
    void (*cpu_usage)(void *context, unsigned percent, unsigned engine, unsigned pcm_dma, unsigned scopes,
                      unsigned peak_us, unsigned dry_blocks);
    void (*song_info)(void *context, const char *title, const char *composer, const char *year, unsigned tick_rate);
};

typedef unsigned (*SndhRender)(void *, signed char *, signed char *, signed char *, signed char *, unsigned);
int play_paula(void *song, UWORD period, SndhRender render,
               const struct PaulaObserver *observer);
int sndh_gui(int (*play_file)(const char *, const struct PaulaObserver *));

#ifdef __cplusplus
}
#endif

#endif