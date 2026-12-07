# SNDH Paula player

SNDH Paula player v0.19 by Estrayk plays Atari ST and STE SNDH music on
AmigaOS 3.x with a 68060 and Paula audio. It sends the three YM2149F
voices to separate Paula channels and uses a fourth channel, when
available, for STE DMA audio mixed to mono.

Open SNDHPaula or run `SNDHPaula --GUI` for the graphical interface.
Use `SNDHPaula --NOGUI tune.sndh` for Shell playback and Ctrl+C to stop.
The GUI shows song metadata, replay frequency, oscilloscopes and
performance counters. Music is available at https://sndh.atari.org/.

## Building

In PowerShell, set `AMIGA_GCC_BIN` to the Windows AmigaPorts
m68k-amigaos-gcc toolchain's bin directory and run `./build-sndh.ps1`.

## Third-party code

- [AtariAudio](https://github.com/arnaud-carre/AtariAudio) by Arnaud Carré
  (Leonard/Oxygene), [MIT](AtariAudio/LICENSE).
- [Musashi](https://github.com/kstenerud/Musashi) by Karl Stenerud,
  [MIT](AtariAudio/src/external/Musashi/LICENSE).
- The ICE 2.4 depacker retains its public-domain notice in its sources.
