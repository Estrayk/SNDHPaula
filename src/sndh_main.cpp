#include "SndhRenderer.h"
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <strings.h>

#include "sndh_player.h"

static const char amiga_version[] __attribute__((used)) =
    "\0$VER: SNDHPaula " SNDH_PLAYER_VERSION " (28.11.2026)";

// AmigaOS 3.2 Shell also uses this when launched without the launcher.
static const char minimum_stack[] __attribute__((used)) = "$STACK: 32768";

static unsigned render(void *song, signed char *a, signed char *b,
                       signed char *c, signed char *ste, unsigned count)
{
    return static_cast<SndhRenderer *>(song)->RenderPaula(a, b, c, ste, count);
}

static int play_file(const char *path, const PaulaObserver *observer)
{
    std::FILE *file = std::fopen(path,"rb");
    if (!file) return 10;
    const bool seek_ok = std::fseek(file,0,SEEK_END)==0;
    const long size = seek_ok ? std::ftell(file) : -1;
    std::unique_ptr<unsigned char[]> data;
    if (size > 16 && size <= 2*1024*1024 && std::fseek(file,0,SEEK_SET)==0) {
        data.reset(new unsigned char[size]);
        if (std::fread(data.get(),1,size,file)!=static_cast<size_t>(size)) data.reset();
    }
    std::fclose(file);
    if (!data) {
        if (!observer) std::puts("Cannot read an SNDH file.");
        return 10;
    }
    constexpr unsigned short period = 144;
    constexpr unsigned sample_rate = 3546895/period;
    using Song = std::unique_ptr<AtariAudioRenderer,decltype(&AtariAudioRenderer::Destroy)>;
    Song song(SndhRenderer::Create(data.get(),size,sample_rate),AtariAudioRenderer::Destroy);
    if (!song || !song->InitSubSong(song->GetSongInfo().defaultSubsong)) {
        if (!observer) std::puts("Cannot initialise SNDH.");
        return 10;
    }

    if (observer && observer->song_info) {
        const auto &info = song->GetSongInfo();
        observer->song_info(observer->context, info.musicName, info.musicAuthor, info.year, info.playerTickRate);
    }

    return play_paula(static_cast<SndhRenderer *>(song.get()),period, render, observer);
}




static int play_gui_file(const char *path, const PaulaObserver *observer)
{
    return play_file(path, observer);
}

int main(int argc, char **argv)
{
    if (argc <= 1 || (argc == 2 && strcasecmp(argv[1], "--gui") == 0))
        return sndh_gui(play_gui_file);

    if (argc == 3 && strcasecmp(argv[1], "--nogui") == 0 && argv[2][0] != '-')
        return play_file(argv[2], nullptr);

    std::puts("Usage: SNDHPaula [--GUI]\n"
              "       SNDHPaula --NOGUI file.sndh");
    return 10;
}
