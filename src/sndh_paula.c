#include <clib/alib_protos.h>
#include <devices/audio.h>
#include <proto/timer.h>
#include <dos/dos.h>
#include <exec/memory.h>
#include <proto/exec.h>
#include <stdio.h>
#include <string.h>

struct Device *TimerBase;

#define PCM_PROFILE_PERIOD 127
unsigned sndh_pcm_countdown;
static ULONG pcm_ticks, pcm_probes;

ULONG sndh_pcm_stamp(void)
{
    struct EClockVal clock;
    ReadEClock(&clock);
    return clock.ev_lo;
}

void sndh_pcm_finish(ULONG start)
{
    pcm_ticks += sndh_pcm_stamp() - start;
    ++pcm_probes;
    sndh_pcm_countdown = PCM_PROFILE_PERIOD;
}

#define BLOCK 512
#define BANKS 3
#define PAULA_PAL_CLOCK 3546895UL
#define SCOPE_HZ 50
#define VOICES 3
#define CIAA_PRA (*(volatile UBYTE *)0xbfe001UL)
#define LED_FILTER_BYPASS (1u << 1)
#define MAX_CHANNELS 4


#include "sndh_player.h"

static unsigned percentage(ULONG ticks, ULONG elapsed)
{
    if (ticks >= elapsed) return 100;
    return (unsigned)((ticks * 100ULL + elapsed / 2) / elapsed);
}

static LONG audio_do_io(struct IORequest *request)
{
    request->io_Flags &= ~IOF_QUICK;
    BeginIO(request);
    return WaitIO(request);
}

int play_paula(void *song, UWORD period, SndhRender render,
               const struct PaulaObserver *observer)
{
    struct MsgPort *port = CreateMsgPort();
    struct IOAudio *control = port ? (struct IOAudio *)CreateIORequest(port,sizeof(*control)) : NULL;
    signed char *pcm = NULL;
    struct IOAudio request[BANKS][MAX_CHANNELS];
    BOOL pending[BANKS][MAX_CHANNELS] = {{FALSE}};
    UBYTE choices[] = {15,7,11,13,14};
    UBYTE channel[MAX_CHANNELS];
    unsigned channels = VOICES, pcm_bytes = 0;
    ULONG allocated = 0;
    LONG device_error;
    BOOL opened = FALSE;
    BOOL restore_led_filter = FALSE;
    struct timerequest *timer = NULL;
    struct EClockVal clock;
    ULONG clock_hz = 0, interval_start = 0, wait_ticks = 0;
    ULONG calibration = 0;
    ULONG engine_ticks = 0, scopes_ticks = 0, peak_ticks = 0;
    unsigned dry_blocks = 0;
    int result = 10;
    unsigned bank, voice, blocks = 0;
    // Alternate even-sized DMA blocks to average one block per 20 ms.
    const ULONG frame_clocks = SCOPE_HZ * (ULONG)period;
    const unsigned frame_samples = observer ? (PAULA_PAL_CLOCK / frame_clocks) & ~1u : BLOCK;
    const ULONG frame_remainder = observer ? PAULA_PAL_CLOCK - frame_samples * frame_clocks : 0;
    ULONG frame_phase = 0;

    if (!control) goto cleanup;
    /* Open first, so device errors and channel allocation errors are distinct. */
    device_error = OpenDevice(AUDIONAME,0,(struct IORequest *)control,0);
    if (device_error) {
        if (!observer) printf("Cannot open audio.device: %ld (io_Error %d).\n",
               (long)device_error,(int)control->ioa_Request.io_Error);
        goto cleanup;
    }
    opened = TRUE;
    control->ioa_Data = choices;
    control->ioa_Length = sizeof(choices);
    control->ioa_Request.io_Flags = ADIOF_NOWAIT;
    control->ioa_Request.io_Message.mn_Node.ln_Pri = ADALLOC_MINPREC;
    control->ioa_Request.io_Command = ADCMD_ALLOCATE;
    device_error = audio_do_io((struct IORequest *)control);
    if (device_error) {
        if (!observer) printf("audio.device opened, but ADCMD_ALLOCATE failed: %ld.\n",
               (long)device_error);
        goto cleanup;
    }
    allocated = (ULONG)control->ioa_Request.io_Unit;
    channels = allocated == 15 ? MAX_CHANNELS : VOICES;
    voice = 0;
    for (unsigned n = 0; n < MAX_CHANNELS; ++n)
        if (allocated & (1UL << n)) channel[voice++] = n;
    if (voice != channels) goto cleanup;
    pcm_bytes = BANKS * channels * BLOCK;
    pcm = AllocMem(pcm_bytes, MEMF_CHIP | MEMF_CLEAR);
    if (!pcm) goto cleanup;
    if (!observer) {
        printf("YM A/B/C -> Paula AUD%u/AUD%u/AUD%u. Ctrl-C to stop.\n",
               (unsigned)channel[0],(unsigned)channel[1],(unsigned)channel[2]);
        if (channels == MAX_CHANNELS)
            printf("STe PCM (mono) -> Paula AUD%u.\n", (unsigned)channel[VOICES]);
        else
            puts("Fourth Paula channel unavailable. STe PCM is muted.");
    }
    control->ioa_Request.io_Command = CMD_STOP;
    if (audio_do_io((struct IORequest *)control)) goto cleanup;

    const ULONG wake_mask = (1UL << port->mp_SigBit) | SIGBREAKF_CTRL_C |
                            (observer ? observer->wake_mask : 0);

    if (observer && observer->cpu_usage) {
        timer = (struct timerequest *)CreateIORequest(port, sizeof(*timer));
        if (timer && OpenDevice(TIMERNAME, UNIT_ECLOCK, &timer->tr_node, 0) == 0) {
            TimerBase = timer->tr_node.io_Device;
            clock_hz = ReadEClock(&clock);
            for (unsigned i = 0; i < 32; ++i) {
                ULONG start = sndh_pcm_stamp();
                calibration += sndh_pcm_stamp() - start;
            }
            pcm_ticks = pcm_probes = 0;
            if (clock_hz) sndh_pcm_countdown = PCM_PROFILE_PERIOD;
            interval_start = sndh_pcm_stamp();
        }
    }

    while (!(SetSignal(0,0) & SIGBREAKF_CTRL_C)) {
        if (clock_hz) {
            ReadEClock(&clock);
            ULONG elapsed = clock.ev_lo - interval_start;
            if (elapsed >= clock_hz) {
                // Wall time outside Exec Wait, including rendering and GUI work.
                ULONG idle = wait_ticks < elapsed ? wait_ticks : elapsed;
                ULONG overhead = (calibration * pcm_probes + 16) >> 5;
                ULONG dac = pcm_ticks > overhead ? (pcm_ticks - overhead) * PCM_PROFILE_PERIOD : 0;
                if (dac > engine_ticks) dac = engine_ticks;
                observer->cpu_usage(observer->context, percentage(elapsed - idle, elapsed),
                                    percentage(engine_ticks - dac, elapsed), percentage(dac, elapsed),
                                    percentage(scopes_ticks, elapsed),
                                    (unsigned)(peak_ticks * 1000000ULL / clock_hz), dry_blocks);
                interval_start = clock.ev_lo;
                wait_ticks = engine_ticks = scopes_ticks = peak_ticks = 0;
                pcm_ticks = pcm_probes = 0;
            }
        }
        if (observer && !observer->poll(observer->context)) break;
        bank = blocks % BANKS;
        for (voice = 0; voice < channels; ++voice) {
            if (pending[bank][voice]) {
                struct IORequest *io = (struct IORequest *)&request[bank][voice];
                while (!CheckIO(io)) {
                    ULONG wait_start = 0;
                    if (clock_hz) {
                        ReadEClock(&clock);
                        wait_start = clock.ev_lo;
                    }
                    ULONG signals = Wait(wake_mask);
                    if (clock_hz) {
                        ReadEClock(&clock);
                        wait_ticks += clock.ev_lo - wait_start;
                    }
                    if ((signals & SIGBREAKF_CTRL_C) ||
                        (observer && (signals & observer->wake_mask) &&
                         !observer->poll(observer->context))) {
                        result = 0;
                        goto cleanup;
                    }
                }
                pending[bank][voice] = FALSE;
                device_error = WaitIO(io);
                if (device_error) {
                    if (!observer) printf("Paula AUD%u write failed: %ld.\n",
                           (unsigned)channel[voice],(long)device_error);
                    goto cleanup;
                }
            }
        }
        unsigned samples = frame_samples;
        frame_phase += frame_remainder;
        if (observer && frame_phase >= 2 * frame_clocks) {
            samples += 2;
            frame_phase -= 2 * frame_clocks;
        }
        signed char *base = pcm + bank * channels * BLOCK;
        ULONG stage_start = 0;
        if (clock_hz) {
            ReadEClock(&clock);
            stage_start = clock.ev_lo;
        }
        const ULONG block_start = stage_start;
        signed char *ste = channels == MAX_CHANNELS ? base + VOICES * BLOCK : NULL;
        unsigned rendered = render(song, base, base + BLOCK, base + 2 * BLOCK, ste, samples);
        if (clock_hz) {
            ReadEClock(&clock);
            engine_ticks += clock.ev_lo - stage_start;
        }
        if (rendered != samples) {
            if (!observer) puts("SNDH renderer stopped before completing an audio block.");
            goto cleanup;
        }
        if (clock_hz && blocks >= BANKS) {
            unsigned newest = bank ? bank - 1 : BANKS - 1;
            for (voice = 0; voice < channels; ++voice) {
                if (CheckIO((struct IORequest *)&request[newest][voice])) {
                    ++dry_blocks;
                    break;
                }
            }
        }
        for (voice = 0; voice < channels; ++voice) {
            struct IOAudio *io = &request[bank][voice];
            *io = *control;
            io->ioa_Request.io_Unit = (struct Unit *)(1UL<<channel[voice]);
            io->ioa_Request.io_Command = CMD_WRITE;
            io->ioa_Request.io_Flags = ADIOF_PERVOL;
            io->ioa_Data = (UBYTE *)(base+voice*BLOCK);
            io->ioa_Length = samples;
            io->ioa_Period = period;
            io->ioa_Volume = 48;
            io->ioa_Cycles = 1;
            BeginIO((struct IORequest *)io);
            pending[bank][voice] = TRUE;
        }
        if (blocks + 1 == BANKS) {
            // The active-low LED bit also controls the switchable audio filter.
            Disable();
            UBYTE pra = CIAA_PRA;
            restore_led_filter = !(pra & LED_FILTER_BYPASS);
            if (restore_led_filter) CIAA_PRA = pra | LED_FILTER_BYPASS;
            Enable();
            control->ioa_Request.io_Command = CMD_START;
            if (audio_do_io((struct IORequest *)control)) goto cleanup;
        }
        if (observer && blocks + 1 >= BANKS) {
            if (clock_hz) {
                ReadEClock(&clock);
                stage_start = clock.ev_lo;
            }
            // The oldest outstanding DMA write is playing. Skip blocks that
            // completed while the renderer was preparing the replacement.
            unsigned audible = (bank + 1) % BANKS;
            while (audible != bank && CheckIO((struct IORequest *)&request[audible][0]))
                audible = (audible + 1) % BANKS;
            observer->samples(observer->context, pcm + audible * channels * BLOCK, BLOCK, channels);
            if (clock_hz) {
                ReadEClock(&clock);
                scopes_ticks += clock.ev_lo - stage_start;
                ULONG block_ticks = clock.ev_lo - block_start;
                if (blocks >= BANKS && block_ticks > peak_ticks) peak_ticks = block_ticks;
            }
        }
        ++blocks;
    }
    result = 0;

cleanup:
    sndh_pcm_countdown = 0;
    if (TimerBase) {
        CloseDevice(&timer->tr_node);
        TimerBase = NULL;
    }
    if (timer) DeleteIORequest((struct IORequest *)timer);
    for (bank=0;bank<BANKS;++bank)
        for (voice = 0; voice < channels; ++voice)
            if (pending[bank][voice]) {
                struct IORequest *io = (struct IORequest *)&request[bank][voice];
                if (!CheckIO(io)) AbortIO(io);
                WaitIO(io);
            }
    if (restore_led_filter) {
        Disable();
        CIAA_PRA &= (UBYTE)~LED_FILTER_BYPASS;
        Enable();
    }
    if (opened) {
        if (allocated) {
            control->ioa_Request.io_Unit = (struct Unit *)allocated;
            control->ioa_Request.io_Command = ADCMD_FREE;
            control->ioa_Request.io_Flags = 0;
            audio_do_io((struct IORequest *)control);
        }
        CloseDevice((struct IORequest *)control);
    }
    if (pcm) FreeMem(pcm, pcm_bytes);
    if (control) DeleteIORequest((struct IORequest *)control);
    if (port) DeleteMsgPort(port);
    return result;
}




