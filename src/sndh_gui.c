#include <exec/libraries.h>
#include <exec/memory.h>
#include <graphics/gfxbase.h>
#include <proto/exec.h>
#include <proto/graphics.h>
#include <proto/intuition.h>
#include <proto/gadtools.h>
#include <proto/asl.h>
#include <proto/dos.h>
#include <stdio.h>
#include <string.h>
#include "sndh_player.h"

#define SCOPE_WIDTH 352
#define SCOPE_HEIGHT 32
#define SCOPE_PITCH 38
#define YM_SCOPES 3
#define SCOPE_COUNT 4
#define SCOPE_WORDS ((SCOPE_WIDTH + 31) / 32)
#define SCOPE_BYTES (SCOPE_WORDS * 4 * SCOPE_HEIGHT)
#define CPU_GAP 4
#define METRICS_GAP 4

enum { METRIC_COLUMNS = 3, METRIC_COUNT = 6 };
enum { LOAD = 1, PLAY, STOP, SCOPES };

struct IntuitionBase *IntuitionBase;
struct GfxBase *GfxBase;
struct Library *GadToolsBase, *AslBase;

static const char *const metric_labels[] = {"CPU", "YM2149F", "PCM-DMA", "Scopes", "Peak", "DMA dry"};
static const char *const metric_examples[] = {"100%", "100%", "100%", "100%", "99.9 ms", "9999"};

struct PlayerWindow {
    struct Window *window;
    struct Gadget *play_button, *stop_button, *load_button, *scopes_button;
    struct DrawInfo *draw_info;
    struct TextAttr font;
    WORD top, width, scope_left, scope_width, info_top, scope_top, cpu_top, scope_pitch;
    WORD rate_x, rate_top;
    unsigned tick_rate;
    char path[512], name[64], song_text[256];
    const char *status;
    APTR visual;
    char metrics[METRIC_COUNT][20];
    WORD metric_width, metric_label_width[METRIC_COUNT], metric_space;
    ULONG *scope_chip;
    ULONG scope_bits[SCOPE_WORDS * SCOPE_HEIGHT];
    signed char pcm[SCOPE_COUNT][SCOPE_WIDTH];
    BOOL playing, stop, closed, has_pcm, scopes_enabled, has_dma, dma_changed;
};

static void paint_metrics(struct PlayerWindow *player, BOOL full)
{
    struct RastPort *rp = player->window->RPort;
    const UWORD *pens = player->draw_info->dri_Pens;
    WORD y = player->cpu_top;
    WORD box_height = rp->Font->tf_YSize + 6;
    WORD x = 12;
    for (WORD i = 0; i < METRIC_COUNT; ++i) {
        if (i == METRIC_COLUMNS) {
            x = 12;
            y += box_height + METRICS_GAP;
        }
        WORD baseline = y + 3 + rp->Font->tf_Baseline;
        WORD width = player->metric_width;
        const char *value = player->metrics[i][0] ? player->metrics[i] : "--";
        UWORD length = strlen(value);
        WORD value_x = x + 4 + player->metric_label_width[i] + player->metric_space;
        WORD right = x + width - 4;
        if (full) {
            DrawBevelBox(rp, x, y, width, box_height,
                         GT_VisualInfo, (ULONG)player->visual,
                         GTBB_Recessed, TRUE, TAG_DONE);
            SetAPen(rp, pens[TEXTPEN]);
            Move(rp, x + 4, baseline);
            Text(rp, (STRPTR)metric_labels[i], strlen(metric_labels[i]));
        }
        if (value_x <= right) {
            SetAPen(rp, pens[BACKGROUNDPEN]);
            RectFill(rp, value_x, y + 3, right, y + box_height - 4);
            while (length && TextLength(rp, (STRPTR)value, length) > right - value_x + 1)
                --length;
            SetAPen(rp, pens[TEXTPEN]);
            Move(rp, value_x, baseline);
            Text(rp, (STRPTR)value, length);
        }
        x += width + METRICS_GAP;
    }
}

static void show_cpu_usage(void *context, unsigned percent, unsigned engine, unsigned pcm_dma, unsigned scopes,
                           unsigned peak_us, unsigned dry_blocks)
{
    struct PlayerWindow *player = context;
    snprintf(player->metrics[0], sizeof(player->metrics[0]), "%u%%", percent);
    snprintf(player->metrics[1], sizeof(player->metrics[1]), "%u%%", engine);
    snprintf(player->metrics[2], sizeof(player->metrics[2]), "%u%%", pcm_dma);
    snprintf(player->metrics[3], sizeof(player->metrics[3]), "%u%%", scopes);
    snprintf(player->metrics[4], sizeof(player->metrics[4]), "%u.%u ms",
             peak_us / 1000, (peak_us % 1000) / 100);
    snprintf(player->metrics[5], sizeof(player->metrics[5]), "%u", dry_blocks);
    paint_metrics(player, FALSE);
}

static unsigned scope_y(signed char amplitude)
{
    unsigned y = (127 - amplitude) >> 3;
    return y < SCOPE_HEIGHT - 1 ? y : SCOPE_HEIGHT - 2;
}

static void scope_span(ULONG *row, unsigned first, unsigned last)
{
    unsigned word = first >> 5;
    unsigned end = last >> 5;
    ULONG left = ~0UL >> (first & 31);
    ULONG right = ~0UL << (31 - (last & 31));
    if (word == end) {
        row[word] |= left & right;
    } else {
        row[word] |= left;
        while (++word < end) row[word] = ~0UL;
        row[end] |= right;
    }
}

// Compose a two-pixel trace in regular RAM, then blit its one-bit mask.
static void paint_scope_bitmap(struct PlayerWindow *player, unsigned voice, WORD y)
{
    struct RastPort *rp = player->window->RPort;
    unsigned width = player->scope_width;
    ULONG *bits = player->scope_bits;
    memset(bits, 0, SCOPE_BYTES);
    unsigned start = 0;
    unsigned previous = scope_y(player->pcm[voice][0]);
    for (unsigned x = 1; x < width; ++x) {
        unsigned next = scope_y(player->pcm[voice][x]);
        if (next == previous) continue;
        scope_span(bits + previous * SCOPE_WORDS, start, x - 1);
        scope_span(bits + (previous + 1) * SCOPE_WORDS, start, x - 1);
        unsigned low = next < previous ? next : previous;
        unsigned high = next > previous ? next : previous;
        // Two columns mask, including a transition across a word boundary.
        const unsigned col = x - 1;
        const unsigned word = col >> 5;
        const unsigned bit = col & 31;
        const ULONG mark = 0xc0000000UL >> bit;
        for (unsigned row = low; row <= high + 1; ++row) {
            ULONG *target = bits + row * SCOPE_WORDS + word;
            target[0] |= mark;
            if (bit == 31) target[1] |= 0x80000000UL;
        }
        start = x;
        previous = next;
    }
    scope_span(bits + previous * SCOPE_WORDS, start, width - 1);
    scope_span(bits + (previous + 1) * SCOPE_WORDS, start, width - 1);
    WaitBlit();
    CopyMemQuick(bits, player->scope_chip, SCOPE_BYTES);
    SetBPen(rp, player->draw_info->dri_Pens[BACKGROUNDPEN]);
    SetDrMd(rp, JAM2);
    BltTemplate((PLANEPTR)player->scope_chip, 0, SCOPE_WORDS * 4, rp,
                player->scope_left + 1, y + 1, width, SCOPE_HEIGHT);
    SetDrMd(rp, JAM1);
}

static void paint_rate(struct PlayerWindow *player)
{
    struct RastPort *rp = player->window->RPort;
    const UWORD *pens = player->draw_info->dri_Pens;
    WORD x = player->rate_x, y = player->rate_top;
    WORD right = player->width - 16;
    if (x > right) return;
    SetAPen(rp, pens[BACKGROUNDPEN]);
    RectFill(rp, x, y, right, y + rp->Font->tf_YSize - 1);
    if (player->tick_rate) {
        char text[32];
        snprintf(text, sizeof(text), "Playing at %u Hz", player->tick_rate);
        UWORD length = strlen(text);
        if (TextLength(rp, (STRPTR)text, length) <= right - x + 1) {
            SetAPen(rp, pens[TEXTPEN]);
            Move(rp, x, y + rp->Font->tf_Baseline);
            Text(rp, (STRPTR)text, length);
        }
    }
}

static void paint_song_info(struct PlayerWindow *player)
{
    struct RastPort *rp = player->window->RPort;
    const UWORD *pens = player->draw_info->dri_Pens;
    WORD info_y = player->info_top;
    SetAPen(rp, pens[BACKGROUNDPEN]);
    RectFill(rp, 12, info_y, player->width - 16, info_y + rp->Font->tf_YSize - 1);
    SetAPen(rp, pens[TEXTPEN]);
    const char *text = player->status;
    if (!text) text = player->song_text[0] ? player->song_text : player->name;
    UWORD length = strlen(text);
    while (length && TextLength(rp, (STRPTR)text, length) > player->width - 28) --length;
    Move(rp, 12, info_y + rp->Font->tf_Baseline);
    Text(rp, (STRPTR)text, length);
}

static void paint(struct PlayerWindow *player, BOOL full)
{
    struct RastPort *rp = player->window->RPort;
    const UWORD *pens = player->draw_info->dri_Pens;
    static const char *labels[] = {"YM A", "YM B", "YM C", "DMA"};
    if (full) {
        paint_song_info(player);
        paint_rate(player);
    }
    for (unsigned voice = 0; voice < SCOPE_COUNT; ++voice) {
        const BOOL dma = voice == YM_SCOPES;
        if (dma && !full && !player->dma_changed) continue;
        const BOOL has_samples = player->has_pcm && (!dma || player->has_dma);
        WORD y = player->scope_top + voice * player->scope_pitch;
        if (full) {
            SetAPen(rp, pens[TEXTPEN]);
            Move(rp, 12, y + (SCOPE_HEIGHT - rp->Font->tf_YSize) / 2 + rp->Font->tf_Baseline);
            Text(rp, (STRPTR)labels[voice], strlen(labels[voice]));
            SetAPen(rp, pens[BACKGROUNDPEN]);
            RectFill(rp, player->scope_left, y, player->scope_left + player->scope_width + 1, y + SCOPE_HEIGHT + 1);
            SetAPen(rp, pens[SHADOWPEN]);
            Move(rp, player->scope_left, y);
            Draw(rp, player->scope_left + player->scope_width + 1, y);
            Draw(rp, player->scope_left + player->scope_width + 1, y + SCOPE_HEIGHT + 1);
            Draw(rp, player->scope_left, y + SCOPE_HEIGHT + 1);
            Draw(rp, player->scope_left, y);
        } else if (!has_samples || !player->scope_chip) {
            SetAPen(rp, pens[BACKGROUNDPEN]);
            RectFill(rp, player->scope_left + 1, y + 1, player->scope_left + player->scope_width, y + SCOPE_HEIGHT);
        }
        SetAPen(rp, pens[TEXTPEN]);
        if (has_samples && player->scope_chip) {
            paint_scope_bitmap(player, voice, y);
        } else if (has_samples) {
            WORD start = player->scope_left + 1;
            WORD right = player->scope_left + player->scope_width;
            WORD amplitude = (127 - player->pcm[voice][0]) >> 3;
            WORD previous = y + 1 + (amplitude < SCOPE_HEIGHT - 1 ? amplitude : SCOPE_HEIGHT - 2);
            for (unsigned x = 1; x < (unsigned)player->scope_width; ++x) {
                amplitude = (127 - player->pcm[voice][x]) >> 3;
                WORD sample_y = y + 1 + (amplitude < SCOPE_HEIGHT - 1 ? amplitude : SCOPE_HEIGHT - 2);
                if (sample_y != previous) {
                    WORD column = player->scope_left + x;
                    WORD low = sample_y < previous ? sample_y : previous;
                    WORD high = sample_y > previous ? sample_y : previous;
                    RectFill(rp, start, previous, column, previous + 1);
                    RectFill(rp, column, low, column + 1, high + 1);
                    start = column + 1;
                    previous = sample_y;
                }
            }
            RectFill(rp, start, previous, right, previous + 1);
        } else {
            WORD center = y + SCOPE_HEIGHT / 2;
            RectFill(rp, player->scope_left + 1, center,
                     player->scope_left + player->scope_width, center + 1);
        }
    }
}

static void show_song_info(void *context, const char *title, const char *composer, const char *year, unsigned tick_rate)
{
    struct PlayerWindow *player = context;
    if (!title || !*title) title = player->name;
    if (!composer) composer = "";
    if (!year) year = "";
    snprintf(player->song_text, sizeof(player->song_text), "%s%s%s%s%s%s",
             title, *composer ? " by " : "", composer,
             *year ? " (" : "", year, *year ? ")" : "");
    player->tick_rate = tick_rate;
    paint_song_info(player);
    paint_rate(player);
}

static BOOL load_song(struct PlayerWindow *player)
{
    struct TagItem options[] = {
        {ASLFR_TitleText, (ULONG)"Load SNDH music"},
        {ASLFR_Window, (ULONG)player->window},
        {ASLFR_TextAttr, (ULONG)&player->font},
        {ASLFR_DoPatterns, TRUE},
        {ASLFR_InitialPattern, (ULONG)"#?.sndh"},
        {TAG_DONE, 0}
    };
    struct FileRequester *request = AllocAslRequest(ASL_FileRequest, options);
    if (!request) return FALSE;
    BOOL loaded = FALSE;
    if (AslRequest(request, NULL) && request->fr_File[0]) {
        char path[sizeof(player->path)];
        if (strlen((char *)request->fr_Drawer) < sizeof(path)) {
            strcpy(path, (char *)request->fr_Drawer);
            if (AddPart((STRPTR)path, request->fr_File, sizeof(path))) {
                strcpy(player->path, path);
                strncpy(player->name, (char *)request->fr_File, sizeof(player->name) - 1);
                player->name[sizeof(player->name) - 1] = '\0';
                player->song_text[0] = 0;
                player->status = NULL;
                loaded = TRUE;
                paint_song_info(player);
            }
        }
    }
    FreeAslRequest(request);
    return loaded;
}

static BOOL poll_window(void *context)
{
    struct PlayerWindow *player = context;
    struct IntuiMessage *message;
    while ((message = GT_GetIMsg(player->window->UserPort))) {
        ULONG event = message->Class;
        struct Gadget *gadget = event == IDCMP_GADGETUP ? message->IAddress : NULL;
        UWORD id = gadget ? gadget->GadgetID : 0;
        UWORD code = message->Code;
        GT_ReplyIMsg(message);
        if (event == IDCMP_VANILLAKEY) {
            if (code == 27) event = IDCMP_CLOSEWINDOW;
            else if (code == 'l' || code == 'L') id = LOAD;
            else if (code == 'p' || code == 'P') id = PLAY;
            else if (code == 's' || code == 'S') id = STOP;
            else if (code == 'o' || code == 'O') id = SCOPES;
        }
        if (event == IDCMP_CLOSEWINDOW) {
            player->closed = TRUE;
            return FALSE;
        }
        if (event == IDCMP_REFRESHWINDOW) {
            GT_BeginRefresh(player->window);
            paint(player, TRUE);
            GT_EndRefresh(player->window, TRUE);
            paint_metrics(player, TRUE);
        }
        if (id == SCOPES) {
            player->scopes_enabled = !player->scopes_enabled;
            player->has_pcm = FALSE;
            GT_SetGadgetAttrs(player->scopes_button, player->window, NULL,
                              GTCB_Checked, player->scopes_enabled, TAG_DONE);
            paint(player, TRUE);
        }
        if (id == STOP && player->playing) player->stop = TRUE;
        if (!player->playing &&
            ((id == LOAD && load_song(player)) || (id == PLAY && player->path[0]))) {
            player->playing = TRUE;
            return TRUE;
        }
    }
    return !player->stop;
}

static void show_block(void *context, const signed char *block, unsigned stride, unsigned channels)
{
    struct PlayerWindow *player = context;
    if (!player->scopes_enabled) return;
    for (unsigned voice = 0; voice < YM_SCOPES; ++voice)
        memcpy(player->pcm[voice], block + voice * stride, player->scope_width);
    const BOOL has_dma = channels > YM_SCOPES;
    player->dma_changed = !player->has_pcm || player->has_dma != has_dma;
    if (has_dma) {
        const signed char *dma = block + YM_SCOPES * stride;
        if (player->dma_changed || memcmp(player->pcm[YM_SCOPES], dma, player->scope_width)) {
            memcpy(player->pcm[YM_SCOPES], dma, player->scope_width);
            player->dma_changed = TRUE;
        }
    }
    player->has_dma = has_dma;
    player->has_pcm = TRUE;
    paint(player, FALSE);
}

static struct Gadget *button(struct Gadget *previous, struct TextAttr *font, APTR visual,
                             UWORD id, WORD x, WORD y, WORD width, WORD height, const char *label)
{
    struct NewGadget gadget = {x, y, width, height, (STRPTR)label, font, id, PLACETEXT_IN, visual, NULL};
    if (!previous) return NULL;
    return CreateGadget(BUTTON_KIND, previous, &gadget, GA_Disabled, id != LOAD, TAG_DONE);
}

int sndh_gui(int (*play_file)(const char *, const struct PaulaObserver *))
{
    struct PlayerWindow player = {0};
    struct Gadget *gadgets = NULL;
    struct Screen *screen = NULL;
    APTR visual = NULL;
    struct TextFont *system_font = NULL;
    WORD button_width = 82, button_height = 20, scopes_x = 283, check_height = 0, height = 0;
    int result = 10;

    IntuitionBase = (struct IntuitionBase *)OpenLibrary((STRPTR)"intuition.library", 37);
    GfxBase = (struct GfxBase *)OpenLibrary((STRPTR)"graphics.library", 37);
    GadToolsBase = OpenLibrary((STRPTR)"gadtools.library", 37);
    AslBase = OpenLibrary((STRPTR)"asl.library", 37);
    if (IntuitionBase && GfxBase && GadToolsBase && AslBase) screen = LockPubScreen(NULL);
    if (screen && (system_font = GfxBase->DefaultFont)) {
        struct RastPort measure;
        InitRastPort(&measure);
        SetFont(&measure, system_font);
        player.font = (struct TextAttr){
            (STRPTR)system_font->tf_Message.mn_Node.ln_Name, system_font->tf_YSize,
            system_font->tf_Style, system_font->tf_Flags
        };
        WORD text_width = TextLength(&measure, (STRPTR)"Load...", 7) + 16;
        if (text_width > button_width) button_width = text_width;
        check_height = system_font->tf_YSize > 11 ? system_font->tf_YSize : 11;
        WORD controls_height = check_height + 2 + system_font->tf_YSize;
        if (controls_height > button_height) button_height = controls_height;
        scopes_x = 12 + 3 * (button_width + 8) + 1;
        player.scope_left = TextLength(&measure, (STRPTR)"YM C", 4) + 24;
        if (player.scope_left < 62) player.scope_left = 62;
        player.width = player.scope_left + SCOPE_WIDTH + 16;
        WORD controls_width = scopes_x + 26 + TextLength(&measure, (STRPTR)"Oscilloscopes", 13) + 8;
        const char *rate_example = "Playing at 999 Hz";
        WORD rate_width = scopes_x + TextLength(&measure, (STRPTR)rate_example, strlen(rate_example)) + 16;
        if (controls_width < rate_width) controls_width = rate_width;
        if (player.width < controls_width) player.width = controls_width;
        player.metric_space = TextLength(&measure, (STRPTR)" ", 1);
        WORD min_metric_width = 0;
        for (WORD i = 0; i < METRIC_COUNT; ++i) {
            player.metric_label_width[i] = TextLength(&measure, (STRPTR)metric_labels[i],
                                                      strlen(metric_labels[i]));
            WORD value_width = TextLength(&measure, (STRPTR)metric_examples[i],
                                          strlen(metric_examples[i]));
            WORD width = player.metric_label_width[i] + player.metric_space + value_width + 8;
            if (width > min_metric_width) min_metric_width = width;
        }
        const WORD metric_margins = 28 + (METRIC_COLUMNS - 1) * METRICS_GAP;
        WORD metrics_width = metric_margins + METRIC_COLUMNS * min_metric_width;
        if (player.width < metrics_width) player.width = metrics_width;
        if (player.width > screen->Width) player.width = screen->Width;
        player.scope_width = player.width - player.scope_left - 16;
        if (player.scope_width > SCOPE_WIDTH) player.scope_width = SCOPE_WIDTH;
        // Share the right edge, leaving any indivisible pixels out of the scope.
        WORD metric_span = player.scope_left + player.scope_width + 2 - 12;
        WORD metric_gaps = (METRIC_COLUMNS - 1) * METRICS_GAP;
        player.metric_width = (metric_span - metric_gaps) / METRIC_COLUMNS;
        player.scope_width -= (metric_span - metric_gaps) % METRIC_COLUMNS;
        visual = GetVisualInfoA(screen, NULL);
        player.visual = visual;
        player.draw_info = GetScreenDrawInfo(screen);
        player.top = screen->WBorTop + screen->Font->ta_YSize + 6;
        player.rate_x = scopes_x;
        player.rate_top = player.top + check_height + 2;
        player.info_top = player.top + button_height + 6;
        player.scope_top = player.info_top + system_font->tf_YSize + 9;
        WORD metrics_height = 2 * (system_font->tf_YSize + 6) + METRICS_GAP + 6;
        WORD fixed_height = player.scope_top + SCOPE_HEIGHT + 2 + CPU_GAP + metrics_height;
        WORD fit_pitch = (screen->Height - screen->BarHeight - 1 - fixed_height) / (SCOPE_COUNT - 1);
        player.scope_pitch = fit_pitch < SCOPE_PITCH ? fit_pitch : SCOPE_PITCH;
        if (player.scope_pitch < SCOPE_HEIGHT + 2) player.scope_pitch = SCOPE_HEIGHT + 2;
        height = fixed_height + (SCOPE_COUNT - 1) * player.scope_pitch;
        player.cpu_top = height - metrics_height;
    }
    if (visual && player.draw_info && player.scope_width > 0) {
        player.load_button = button(CreateContext(&gadgets), &player.font, visual, LOAD,
                                    12, player.top, button_width, button_height, "Load...");
        player.play_button = button(player.load_button, &player.font, visual, PLAY,
                                    12 + button_width + 8, player.top, button_width, button_height, "Play");
        player.stop_button = button(player.play_button, &player.font, visual, STOP,
                                    12 + 2 * (button_width + 8), player.top, button_width, button_height, "Stop");
    }
    if (player.stop_button) {
        struct NewGadget scopes = {
            scopes_x, player.top, 26, check_height, (STRPTR)"Oscilloscopes", &player.font,
            SCOPES, PLACETEXT_RIGHT, visual, NULL
        };
        player.scopes_enabled = TRUE;
        player.scopes_button = CreateGadget(CHECKBOX_KIND, player.stop_button, &scopes,
                                           GTCB_Checked, player.scopes_enabled, TAG_DONE);
    }
    if (player.scopes_button) {
        player.window = OpenWindowTags(NULL, WA_PubScreen, (ULONG)screen,
            WA_Left, screen->Width - player.width >= 32 ? 32 : 0,
            WA_Top, screen->Height - height >= 25 ? 25 : (screen->Height > height ? screen->Height - height : 0),
            WA_Width, player.width, WA_Height, height,
            WA_Title, (ULONG)("SNDH Paula player v" SNDH_PLAYER_VERSION " by Estrayk"), WA_Gadgets, (ULONG)gadgets,
            WA_CloseGadget, TRUE, WA_DragBar, TRUE, WA_DepthGadget, TRUE,
            WA_Activate, TRUE, WA_SimpleRefresh, TRUE,
            WA_IDCMP, IDCMP_CLOSEWINDOW | IDCMP_GADGETUP | IDCMP_REFRESHWINDOW | IDCMP_VANILLAKEY, TAG_DONE);
    }
    if (player.window) {
        SetFont(player.window->RPort, system_font);
        player.scope_chip = AllocMem(SCOPE_BYTES, MEMF_CHIP);
        struct PaulaObserver observer = {
            &player, 1UL << player.window->UserPort->mp_SigBit, poll_window, show_block, show_cpu_usage, show_song_info
        };
        player.status = "Select an SNDH file";
        GT_RefreshWindow(player.window, NULL);
        paint_metrics(&player, TRUE);
        paint(&player, TRUE);
        while (!player.closed) {
            WaitPort(player.window->UserPort);
            poll_window(&player);
            if (!player.playing) continue;
            player.status = NULL;
            GT_SetGadgetAttrs(player.load_button, player.window, NULL, GA_Disabled, TRUE, TAG_DONE);
            GT_SetGadgetAttrs(player.play_button, player.window, NULL, GA_Disabled, TRUE, TAG_DONE);
            GT_SetGadgetAttrs(player.stop_button, player.window, NULL, GA_Disabled, FALSE, TAG_DONE);
            int error = play_file(player.path, &observer);
            player.playing = player.stop = player.has_pcm = FALSE;
            player.tick_rate = 0;
            if (player.closed) break;
            memset(player.metrics, 0, sizeof(player.metrics));
            paint_metrics(&player, FALSE);
            GT_SetGadgetAttrs(player.stop_button, player.window, NULL, GA_Disabled, TRUE, TAG_DONE);
            GT_SetGadgetAttrs(player.play_button, player.window, NULL, GA_Disabled, FALSE, TAG_DONE);
            GT_SetGadgetAttrs(player.load_button, player.window, NULL, GA_Disabled, FALSE, TAG_DONE);
            if (error) player.status = "Cannot load or play this SNDH file";
            paint(&player, TRUE);
        }
        if (player.scope_chip) {
            WaitBlit();
            FreeMem(player.scope_chip, SCOPE_BYTES);
        }
        CloseWindow(player.window);
        result = 0;
    }
    if (result != 0) {
        if (!screen) puts("SNDH GUI: cannot lock the default public screen.");
        else if (!system_font) puts("SNDH GUI: default system font is unavailable.");
        else if (!visual || !player.draw_info) puts("SNDH GUI: cannot read public-screen drawing information.");
        else if (!player.scopes_button)
            printf("SNDH GUI: cannot create controls (font %s %u).\n",
                   player.font.ta_Name, (unsigned)player.font.ta_YSize);
        else
            printf("SNDH GUI: cannot open a %ux%u window on the %ux%u public screen.\n",
                   (unsigned)player.width, (unsigned)height, (unsigned)screen->Width, (unsigned)screen->Height);
    }
    if (gadgets) FreeGadgets(gadgets);
    if (player.draw_info) FreeScreenDrawInfo(screen, player.draw_info);
    if (visual) FreeVisualInfo(visual);
    if (screen) UnlockPubScreen(NULL, screen);
    if (AslBase) CloseLibrary(AslBase);
    if (GadToolsBase) CloseLibrary(GadToolsBase);
    if (GfxBase) CloseLibrary((struct Library *)GfxBase);
    if (IntuitionBase) CloseLibrary((struct Library *)IntuitionBase);
    return result;
}