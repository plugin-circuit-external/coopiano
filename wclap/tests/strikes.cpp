/*
    No note may be lost where the host can't start a thread. Plays all 11176 pairs of key and velocity, far more than the
    solver's memory holds, then the loudest velocities on the lowest keys, live and offline. From the repository's folder:

    c++ -std=c++17 -O2 -DCOOPIANO_VERSION='"test"' -I. -I<clap>/include wclap/tests/strikes.cpp -o /tmp/strikes && /tmp/strikes
*/

#include "../module.cpp"

#include <cerrno>
#include <pthread.h>

// std::thread throws with this
extern "C" int pthread_create (pthread_t*, const pthread_attr_t*, void* (*) (void*), void*) { return EAGAIN; }

namespace
{
int failures = 0;

void expect (bool ok, const char* what, long number)
{
    std::printf ("%s %s: %ld\n", ok ? "ok  " : "FAIL", what, number);
    failures += ! ok;
}

struct Player
{
    static constexpr uint32_t frames = 128;
    clap_host host {};
    const clap_plugin* plugin = nullptr;
    std::array<float, frames> left {}, right {};

    explicit Player (bool isOffline)
    {
        host.clap_version = CLAP_VERSION;
        host.get_extension = [] (const clap_host*, const char*) -> const void* { return nullptr; };
        host.request_callback = [] (const clap_host*) {};
        plugin = createPlugin (&host);
        plugin->init (plugin);
        render.set (plugin, isOffline ? CLAP_RENDER_OFFLINE : CLAP_RENDER_REALTIME);
        plugin->activate (plugin, 48000.0, 1, frames);
    }
    ~Player()
    {
        plugin->deactivate (plugin);
        plugin->destroy (plugin);
    }

    float block (const std::vector<clap_event_note>& notes = {})
    {
        using Notes = std::vector<clap_event_note>;
        const clap_input_events in { const_cast<Notes*> (&notes),
            [] (const clap_input_events* e) { return (uint32_t) static_cast<const Notes*> (e->ctx)->size(); },
            [] (const clap_input_events* e, uint32_t i) { return &(*static_cast<const Notes*> (e->ctx))[i].header; } };
        float* channels[] = { left.data(), right.data() };
        clap_audio_buffer output {};
        output.data32 = channels;
        output.channel_count = 2;
        clap_process process {};
        process.frames_count = frames;
        process.audio_outputs = &output;
        process.audio_outputs_count = 1;
        process.in_events = &in;
        plugin->process (plugin, &process);
        float peak = 0;
        for (const float sample : left)
            peak = std::max (peak, std::abs (sample));
        return peak;
    }

    static clap_event_note on (int key, int velocity, uint32_t time = 0)
    {
        return { { sizeof (clap_event_note), time, 0, CLAP_EVENT_NOTE_ON, 0 }, -1, 0, 0, (int16_t) key, velocity / 127.0 };
    }

    // Whether it sounds with its own block
    bool startsAtOnce (int key, int velocity)
    {
        plugin->reset (plugin);
        block ({ on (key, velocity) });
        return self (plugin).engine->active_voices() == 1 && self (plugin).waitingCount == 0;
    }
};

void play (bool isOffline)
{
    std::printf ("%s\n", isOffline ? "offline" : "live");
    Player player (isOffline);
    auto& piano = self (player.plugin);
    expect (piano.solver->isSliced(), "no thread", 1);

    // Before anything is solved
    std::vector<clap_event_note> chord;
    for (int key = 21; key <= 108; ++key)
        chord.push_back (Player::on (key, 1 + key * 37 % 127));
    player.block (chord);
    long blocks = 0;
    for (; piano.waitingCount > 0 && blocks < 20000; ++blocks)
        player.block();
    expect (piano.engine->active_voices() == 88, "all keys at the very start, blocks until the last one sounds", blocks);
    if (! isOffline)
        for (int i = 0; i < 60 * 375; ++i) // the base set is there after some seconds
            player.block();

    long pairs = 0, missing = 0;
    for (int i = 0; i < 88 * 127; ++i, ++pairs)
    {
        const int pair = (int) ((long) i * 6007 % (88 * 127)); // every one once, in no order
        missing += ! player.startsAtOnce (21 + pair / 127, 1 + pair % 127);
        for (int k = 0; ! isOffline && k < 12; ++k) // time to solve it
            player.block();
    }
    expect (missing == 0, "pairs played", pairs);

    missing = 0;
    float quietest = 1;
    for (const int velocity : { 127, 121, 1 })
        for (int key = 21; key < 33; ++key)
        {
            missing += ! player.startsAtOnce (key, velocity);
            float peak = 0;
            for (int i = 0; i < 80; ++i)
                peak = std::max (peak, player.block());
            if (velocity > 1)
                quietest = std::min (quietest, peak);
        }
    expect (missing == 0 && quietest > 0.05f, "low keys afterwards, lowest peak in thousandths", (long) (quietest * 1000));
}

// More different strikes in one offline block than there is memory for. The engine plays the first 160 and refuses the others, so
// the sound has to be that of the first 160 alone: none of their strikes went before it was played.
void playBurst()
{
    std::vector<clap_event_note> notes;
    for (int i = 0; i < 2000; ++i)
        notes.push_back (Player::on (21 + i % 88, 1 + i * 61 % 127, (uint32_t) (i * 128 / 2000)));
    Player all (true), first (true);
    all.block (notes);
    notes.resize (160);
    first.block (notes);
    int different = 0;
    for (int i = 0; i < 100; ++i, all.block(), first.block())
        different += all.left != first.left;
    expect (different == 0 && self (first.plugin).engine->active_voices() == 160, "offline, blocks that differ after 2000 notes at once", different);
}
} // namespace

int main()
{
    for (int velocity = 1; velocity <= 127; ++velocity)
        if (std::abs (StrikeSolver::nearestBase (velocity) - velocity) > StrikeSolver::nearest)
            expect (false, "no neighbour in the base set", velocity);
    play (false);
    play (true);
    playBurst();
    return failures;
}
