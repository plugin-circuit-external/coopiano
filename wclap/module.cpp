/*
    coopiano as a CLAP instrument: Peter Cooper's piano, instrument::Engine behind its own rate adapter piano_host::Adapter.

    Ids, parameters, state format and the way strikes are scheduled follow the first WebCLAP version by André Michelle
    (open-webclap, ports/coopiano, commit 006dc71, MIT). This one is written for hosts with an audio thread and a main thread:

    - Strikes. Each key and velocity needs a solution of the hammer's contact, milliseconds of work. A thread of our own solves
      them, the audio thread asks for them and finds them through atomics. Where a host refuses threads (a web page in one audio
      worklet), the audio thread solves in slices, a sixth of the time or a quarter while a note waits, less when playing needs it,
      in memory taken before: eight velocities of each key stay for good, of the others the oldest make room for new ones.
      A missing strike is played at once with the nearest velocity there is (up to 8 of 127 away) and solved for the next time.
      Only in the first seconds a note can be without such a neighbour. It waits then, a chord of many keys up to a second.
    - Values go between the threads through atomics and rings: no locks, no allocations, no logging in process().
    - Values the host changed reach the page (ui/index.html) through on_main_thread, at most 50 times a second. The page doesn't
      ask for them: Safari stops the timers of a frame that nobody has clicked yet.
*/

#include <clap/clap.h>
#include <clap/ext/draft/webview.h>

#include "piano_host.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

namespace
{
constexpr const char* pluginId = "com.peterc.coopiano";

enum ParamId : clap_id { volumeId, reverbId, sustainId, paramCount };

struct ParamSpec { const char* name; double min, max, value; };

constexpr ParamSpec paramSpecs[paramCount] = {
    { "Volume", -24.0, 12.0, 0.0 }, // dB on the engine's calibrated gain
    { "Reverb", 0.0, 1.0, 0.3 },    // the original's default
    { "Sustain", 0.0, 1.0, 0.0 },   // pedal position, 0 up .. 1 down
};

using Event = instrument::MidiEvent;

// One writer, one reader
template <typename T, uint32_t size>
class Ring
{
    static_assert ((size & (size - 1)) == 0);
    std::array<T, size> items {};
    std::atomic<uint32_t> head { 0 }, tail { 0 };

public:
    bool push (const T& item) noexcept
    {
        const auto t = tail.load (std::memory_order_relaxed);
        if (t - head.load (std::memory_order_acquire) == size)
            return false;
        items[t % size] = item;
        tail.store (t + 1, std::memory_order_release);
        return true;
    }
    const T* front() const noexcept
    {
        const auto h = head.load (std::memory_order_relaxed);
        return h == tail.load (std::memory_order_acquire) ? nullptr : &items[h % size];
    }
    void pop() noexcept { head.store (head.load (std::memory_order_relaxed) + 1, std::memory_order_release); }
    bool pop (T& item) noexcept
    {
        const T* first = front();
        if (first == nullptr)
            return false;
        item = *first;
        pop();
        return true;
    }
};

//======================================================================================================================
// Decides which strike is solved next. step() runs on the solver thread, or on the audio thread if there is none.
class StrikeSolver
{
public:
    struct Strike { uint8_t key = 0, velocity = 0; };

    // Solved for every key first and kept for good. Every velocity is within 8 of one of them.
    static constexpr std::array<uint8_t, 8> base { 59, 93, 25, 127, 76, 42, 110, 8 };
    static constexpr int nearest = 8;
    // With a thread these follow. Every velocity is then within 2 of a solved one.
    static constexpr int spacing = 5, firstExtra = 3;

    // Without a thread: memory for the base set, which takes 463689 doubles, and for some 1500 other strikes
    static constexpr size_t baseDoubles = 500000, otherDoubles = 1000000; // 12 MB

    explicit StrikeSolver (instrument::StrikeBank& b, const std::vector<Event>& e) : bank (b), pending (e)
    {
        for (const auto v : base)
            velocities[velocityCount++] = v;
        baseCount = velocityCount;
        for (int v = firstExtra; v <= 127; v += spacing)
            if (! isBase (v))
                velocities[velocityCount++] = (uint8_t) v;
    }
    ~StrikeSolver() { stop(); }

    static bool isBase (int velocity) noexcept { return std::find (base.begin(), base.end(), velocity) != base.end(); }

    static int nearestBase (int velocity) noexcept
    {
        return *std::min_element (base.begin(), base.end(),
                                  [&] (int a, int b) { return std::abs (a - velocity) < std::abs (b - velocity); });
    }

    // Main thread, no process() running
    void start()
    {
        if (sliced || thread.joinable())
            return;
        try
        {
            if (builder == nullptr)
                builder = std::make_unique<instrument::StrikeBuilder> (bank);
            quit.store (false, std::memory_order_relaxed);
            thread = std::thread ([this] { run(); });
        }
        catch (const std::system_error&)
        {
            // Some strikes may be there already, solved by a thread that has ended: they stay
            builder.reset();
            builder = std::make_unique<instrument::StrikeBuilder> (bank, baseDoubles, otherDoubles);
            sliced = true;
        }
    }

    void stop()
    {
        quit.store (true, std::memory_order_release);
        if (thread.joinable())
            thread.join();
    }

    bool isSliced() const noexcept { return sliced; }

    // Audio thread
    bool need (int key, int velocity) noexcept { return urgent.push ({ (uint8_t) key, (uint8_t) velocity }); }
    void want (int key, int velocity) noexcept { wanted.push ({ (uint8_t) key, (uint8_t) velocity }); }

    // Audio thread without a solver thread: about this many milliseconds of solving
    void slice (double budgetMs) noexcept
    {
        if (idle && urgent.front() == nullptr && wanted.front() == nullptr)
            return;
        const auto start = std::chrono::steady_clock::now();
        const long spent = step ((long) (budgetMs * workPerMs), baseCount);
        measuredWork += (double) spent;
        measuredMs += std::chrono::duration<double, std::milli> (std::chrono::steady_clock::now() - start).count();
        if (measuredMs >= 50.0) // the clock may tick in whole milliseconds
        {
            workPerMs = std::clamp (std::clamp (measuredWork / measuredMs, 0.8 * workPerMs, 1.25 * workPerMs), 5.0e4, 3.0e6);
            measuredWork = measuredMs = 0;
        }
    }

    // Audio thread, offline without a solver thread: until everything asked for is there. Ends in any case: each strike is
    // solved once, and one that finds no room because of the pending events is given up.
    void finishNeeded() noexcept
    {
        while (urgent.front() != nullptr || (builder->busy() && isUrgent))
            step (1000000, baseCount);
    }

private:
    bool next (size_t fillVelocities) noexcept
    {
        Strike s;
        while (urgent.pop (s))
            if (! bank.has (s.key, s.velocity))
                return begin (s, true);
        while (wanted.pop (s))
            if (! bank.has (s.key, s.velocity))
                return begin (s, false);
        for (; fillIndex < fillVelocities * 88; ++fillIndex)
        {
            s = { (uint8_t) (21 + fillIndex % 88), velocities[fillIndex / 88] };
            if (! bank.has (s.key, s.velocity))
                return begin (s, false);
        }
        return false;
    }

    bool begin (Strike s, bool isNeeded) noexcept
    {
        builder->start (s.key, s.velocity, isBase (s.velocity));
        isUrgent = isNeeded;
        return true;
    }

    // Work in mode-steps. An unfinished strike that nobody waits for makes room for one that is needed.
    long step (long work, size_t fillVelocities) noexcept
    {
        // Without a thread, a strike that an event of this block will play has to stay
        const auto isPending = [this] (int key, int velocity) {
            return std::any_of (pending.begin(), pending.end(), [=] (const Event& e) {
                return e.type == Event::Type::note_on && std::clamp (e.key, 21, 108) == key && e.velocity == velocity;
            });
        };
        constexpr long setup = 20000; // copying a key's strings, about
        long spent = 0;
        while (spent < work)
        {
            if (! builder->busy() || (! isUrgent && urgent.front() != nullptr))
            {
                if (! next (fillVelocities))
                {
                    idle = true;
                    return spent;
                }
                idle = false;
                spent += setup;
            }
            else
                spent += builder->advance (work - spent, isPending);
        }
        return spent;
    }

    void run() noexcept
    {
        while (! quit.load (std::memory_order_acquire))
            if (step (500000, velocityCount) == 0)
                std::this_thread::sleep_for (std::chrono::milliseconds (5));
    }

    instrument::StrikeBank& bank;
    const std::vector<Event>& pending; // read only without a thread
    std::unique_ptr<instrument::StrikeBuilder> builder;
    std::array<uint8_t, 64> velocities {}; // the base set, then the others
    size_t velocityCount = 0, baseCount = 0;
    Ring<Strike, 1024> urgent;
    Ring<Strike, 256> wanted;
    size_t fillIndex = 0;
    bool isUrgent = false, idle = false, sliced = false;
    std::thread thread;
    std::atomic<bool> quit { false };
    double workPerMs = 3.0e5, measuredWork = 0, measuredMs = 0; // on an M1 about 8e5
};

//======================================================================================================================
struct Coopiano
{
    clap_plugin plugin {};
    const clap_host* host = nullptr;
    const clap_host_params* hostParams = nullptr;
    const clap_host_state* hostState = nullptr;
    const clap_host_latency* hostLatency = nullptr;
    const clap_host_webview* hostWebview = nullptr;

    std::unique_ptr<instrument::Engine> engine;
    std::unique_ptr<piano_host::Adapter> adapter;
    std::unique_ptr<StrikeSolver> solver;
    double sampleRate = 48000;
    size_t maxFrames = 0;
    uint32_t reportedLatency = 0;
    std::atomic<bool> active { false }, offline { false };

    // Written by either thread, the last one wins
    std::array<std::atomic<double>, paramCount> values;
    std::array<std::atomic<bool>, paramCount> forAudio {}, forPage {};

    struct OutEvent { uint16_t type; clap_id id; double value; };
    Ring<OutEvent, 1024> outEvents; // from the page to the host

    // Audio thread
    static constexpr size_t maxEvents = 2048, maxWaiting = 512;
    std::vector<Event> events;                // of the next adapter call
    std::array<Event, maxWaiting> waiting {}; // notes without a strike, and what follows on their keys
    size_t waitingCount = 0, waitingNotes = 0;
    std::array<double, 16> midiPedal {};
    uint64_t noteSequence = 1;

    size_t sincePageUpdate = 0;
    double playingLoad = 0, playingMs = 0, audioMs = 0; // of playing alone, 1 = all of the time there is

    std::atomic<bool> guiCreated { false };

    Coopiano()
    {
        for (clap_id id = 0; id < paramCount; ++id)
            values[id].store (paramSpecs[id].value, std::memory_order_relaxed);
    }

    template <typename T>
    void hostExtension (const T*& extension, const char* id)
    {
        extension = static_cast<const T*> (host->get_extension (host, id));
    }

    bool init()
    {
        hostExtension (hostParams, CLAP_EXT_PARAMS);
        hostExtension (hostState, CLAP_EXT_STATE);
        hostExtension (hostLatency, CLAP_EXT_LATENCY);
        hostExtension (hostWebview, CLAP_EXT_WEBVIEW);
        try
        {
            engine = std::make_unique<instrument::Engine>();
            engine->build_strike_cache (1.0, true);
            solver = std::make_unique<StrikeSolver> (*engine->strike_bank(), events);
            adapter = std::make_unique<piano_host::Adapter> (*engine);
            events.reserve (maxEvents);
            return true;
        }
        catch (const std::exception&)
        {
            return false;
        }
    }

    bool activate (double rate, uint32_t maximumFrames)
    {
        if (! piano_host::supported_rate (rate))
            return false; // 44.1, 48, 88.2 and 96 kHz
        try
        {
            maxFrames = std::clamp<size_t> (maximumFrames, 32, 4096); // the resampler's own limit is 8192, render() goes in pieces
            adapter->prepare (rate, maxFrames, maxEvents);
            solver->start();
        }
        catch (const std::exception&)
        {
            return false;
        }
        sampleRate = rate;
        const auto now = (uint32_t) adapter->latency_samples();
        if (std::exchange (reportedLatency, now) != now && hostLatency != nullptr)
            hostLatency->changed (host);
        clear();
        active.store (true, std::memory_order_release);
        return true;
    }

    void deactivate()
    {
        active.store (false, std::memory_order_release);
        solver->stop();
    }

    void reset()
    {
        adapter->reset();
        clear();
    }

    void clear()
    {
        waitingCount = waitingNotes = 0;
        midiPedal.fill (0.0);
        for (auto& flag : forAudio)
            flag.store (true, std::memory_order_release);
    }

    // --- values -------------------------------------------------------------------------------------------------------

    double value (clap_id id) const noexcept { return values[id].load (std::memory_order_relaxed); }

    bool setValue (clap_id id, double v) noexcept
    {
        if (id >= paramCount || ! std::isfinite (v))
            return false;
        values[id].store (std::clamp (v, paramSpecs[id].min, paramSpecs[id].max), std::memory_order_relaxed);
        return true;
    }

    // Audio thread: takes a value over into the engine, the pedal as events at this offset
    void apply (clap_id id, size_t offset)
    {
        if (id == volumeId)
            engine->set_gain (instrument::Settings {}.gain * std::pow (10.0, value (volumeId) / 20.0));
        else if (id == reverbId)
            engine->set_reverb_mix (value (reverbId));
        else
            for (int channel = 0; channel < 16; ++channel)
                pedal (offset, channel);
    }

    // --- notes, audio thread ------------------------------------------------------------------------------------------

    void push (const Event& event) noexcept
    {
        if (events.size() < maxEvents)
            events.push_back (event);
    }

    void pedal (size_t offset, int channel)
    {
        Event event;
        event.type = Event::Type::pedal;
        event.offset = offset;
        event.channel = channel;
        event.position = std::max (value (sustainId), midiPedal[(size_t) channel]);
        push (event);
    }

    static int physical (int key) { return std::clamp (key, 21, 108); }

    int nearestSolved (int key, int velocity) const
    {
        for (int distance = 1; distance <= StrikeSolver::nearest; ++distance)
            for (const int v : { velocity - distance, velocity + distance })
                if (engine->has_strike (key, v))
                    return v;
        return 0;
    }

    bool isWaiting (int key, int channel) const
    {
        return std::any_of (waiting.begin(), waiting.begin() + (std::ptrdiff_t) waitingCount,
                            [&] (const Event& e) { return e.key == key && e.channel == channel; });
    }

    bool endsWaitingNote (const Event& event) const
    {
        for (size_t i = waitingCount; i-- > 0;)
            if (waiting[i].key == event.key && waiting[i].channel == event.channel)
                return waiting[i].type == Event::Type::note_on;
        return false;
    }

    void wait (const Event& event)
    {
        // One note off at most follows each note on, so there is always room for it
        if (event.type == Event::Type::note_on ? waitingNotes < maxWaiting / 2 : endsWaitingNote (event))
        {
            waitingNotes += event.type == Event::Type::note_on;
            waiting[waitingCount++] = event;
        }
    }

    // velocity 0: off
    void note (size_t offset, int channel, int key, int velocity)
    {
        if (key < 0 || key > 127 || channel < 0 || channel > 15)
            return;
        Event event;
        event.offset = offset;
        event.channel = channel;
        event.key = key;
        event.velocity = velocity;
        event.type = velocity > 0 ? Event::Type::note_on : Event::Type::note_off;
        if (velocity > 0) // as in the original's live host
            event.seed = 0x9e3779b97f4a7c15ULL ^ (noteSequence++ * 0x100000001b3ULL) ^ ((uint64_t) key << 32);
        if (isWaiting (key, channel))
        {
            if (velocity > 0 && ! engine->has_strike (key, velocity))
                solver->need (physical (key), velocity);
            return wait (event);
        }
        if (velocity == 0 || engine->has_strike (key, velocity))
            return push (event);

        if (offline.load (std::memory_order_relaxed)) // nobody is listening: the exact strike, at its sample
        {
            if (! solver->isSliced())
            {
                while (! solver->need (physical (key), velocity))
                    std::this_thread::yield();
                while (! engine->has_strike (key, velocity))
                    std::this_thread::yield();
                return push (event);
            }
            // The base set's strike always finds room, should the block's other notes need all of the memory
            for (const int v : { velocity, StrikeSolver::nearestBase (velocity) })
            {
                solver->finishNeeded();
                solver->need (physical (key), v);
                solver->finishNeeded();
                event.velocity = v;
                if (engine->has_strike (key, v))
                    return push (event);
            }
        }
        if (const int neighbour = nearestSolved (key, velocity); neighbour > 0)
        {
            solver->want (physical (key), velocity);
            event.velocity = neighbour;
            return push (event);
        }
        solver->need (physical (key), velocity);
        wait (event); // until the strike is there, or a neighbour, which the fill brings at the latest
    }

    // -1 stands for all
    void noteOff (size_t offset, int channel, int key)
    {
        for (int c = channel < 0 ? 0 : channel; c <= (channel < 0 ? 15 : channel); ++c)
            for (int k = key < 0 ? 21 : key; k <= (key < 0 ? 108 : key); ++k)
                if (key >= 0 || engine->held_count (c, k) > 0 || isWaiting (k, c))
                    note (offset, c, k, 0);
    }

    // What waited and can be played now goes to the start of the block, in order for each key. A note's end follows a block later
    // at the earliest.
    void serveWaiting()
    {
        size_t kept = 0;
        std::array<uint16_t, 128> blocked {}; // by key, a bit for each channel
        for (size_t i = 0; i < waitingCount; ++i)
        {
            auto event = waiting[i];
            auto& mask = blocked[(size_t) event.key];
            const auto bit = (uint16_t) (1u << event.channel);
            const bool on = event.type == Event::Type::note_on;
            if ((mask & bit) == 0 && on && ! engine->has_strike (event.key, event.velocity))
                if (const int neighbour = nearestSolved (event.key, event.velocity); neighbour > 0)
                    event.velocity = neighbour;
            if ((mask & bit) != 0 || (on && ! engine->has_strike (event.key, event.velocity)))
            {
                mask |= bit;
                waiting[kept++] = event;
                continue;
            }
            if (on)
            {
                mask |= bit;
                --waitingNotes;
            }
            event.offset = 0;
            push (event);
        }
        waitingCount = kept;
    }

    void midi (const uint8_t* data, size_t offset)
    {
        const int status = data[0] & 0xf0, channel = data[0] & 0x0f;
        if (status == 0x90 || status == 0x80)
            note (offset, channel, data[1] & 127, status == 0x90 ? data[2] & 127 : 0);
        else if (status == 0xb0 && data[1] == 64)
        {
            midiPedal[(size_t) channel] = (data[2] & 127) / 127.0;
            pedal (offset, channel);
        }
        else if (status == 0xb0 && (data[1] == 120 || data[1] == 123))
            noteOff (offset, channel, -1);
    }

    // --- without a solver thread --------------------------------------------------------------------------------------

    // The part of a block that solving may take: a sixth, a quarter while a note waits, less if playing leaves less room
    double solvingShare() const noexcept
    {
        const double room = 0.55 - playingLoad;
        return waitingCount > 0 ? std::clamp (room, 0.06, 0.25) : std::clamp (room, 0.01, 1.0 / 6.0);
    }

    void measureLoad (double playedMs, double blockMs) noexcept
    {
        playingMs += playedMs;
        audioMs += blockMs;
        if (audioMs < 100.0) // the clock may tick in whole milliseconds
            return;
        playingLoad += 0.5 * (playingMs / audioMs - playingLoad);
        playingMs = audioMs = 0;
    }

    // --- process ------------------------------------------------------------------------------------------------------

    // count frames with the events so far, whose offsets count from its start
    bool render (float* left, float* right, size_t count)
    {
        size_t done = 0, next = 0;
        bool ok = true;
        do
        {
            const size_t end = std::min (done + maxFrames, count), first = next;
            while (next < events.size() && (events[next].offset < end || end == count))
                events[next++].offset -= done;
            ok &= adapter->process (left + done, right + done, end - done, events.data() + first, next - first);
            done = end;
        } while (done < count);
        events.clear();
        return ok;
    }

    clap_process_status process (const clap_process& block)
    {
        if (block.audio_outputs_count < 1 || block.audio_outputs[0].channel_count < 2 || block.audio_outputs[0].data32 == nullptr)
            return CLAP_PROCESS_ERROR;
        const size_t frames = block.frames_count;
        float* left = block.audio_outputs[0].data32[0];
        float* right = block.audio_outputs[0].data32[1];

        events.clear();
        for (clap_id id = 0; id < paramCount; ++id)
            if (forAudio[id].exchange (false, std::memory_order_acq_rel))
                apply (id, 0);
        const bool sliced = solver->isSliced();
        const double blockMs = 1000.0 * (double) frames / sampleRate;
        if (sliced)
        {
            if (offline.load (std::memory_order_relaxed))
                solver->finishNeeded();
            solver->slice (blockMs * solvingShare());
        }
        const auto playingStart = sliced ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point {};
        if (waitingCount > 0)
            serveWaiting();

        size_t start = 0; // Volume and Reverb hold for a whole render() call
        bool ok = true;
        const uint32_t count = block.in_events->size (block.in_events);
        for (uint32_t i = 0; i < count; ++i)
        {
            const clap_event_header* header = block.in_events->get (block.in_events, i);
            if (header->space_id != CLAP_CORE_EVENT_SPACE_ID)
                continue;
            const size_t time = std::clamp<size_t> (header->time, start, frames), offset = time - start;
            switch (header->type)
            {
                case CLAP_EVENT_NOTE_ON:
                {
                    const auto* e = reinterpret_cast<const clap_event_note*> (header);
                    note (offset, std::max<int> (e->channel, 0), e->key, std::clamp ((int) std::lround (e->velocity * 127.0), 1, 127));
                    break;
                }
                case CLAP_EVENT_NOTE_OFF:
                case CLAP_EVENT_NOTE_CHOKE:
                {
                    const auto* e = reinterpret_cast<const clap_event_note*> (header);
                    noteOff (offset, e->channel, e->key);
                    break;
                }
                case CLAP_EVENT_MIDI:
                    midi (reinterpret_cast<const clap_event_midi*> (header)->data, offset);
                    break;
                case CLAP_EVENT_PARAM_VALUE:
                {
                    const auto* e = reinterpret_cast<const clap_event_param_value*> (header);
                    if (! setValue (e->param_id, e->value))
                        break;
                    forPage[e->param_id].store (true, std::memory_order_release);
                    if (e->param_id != sustainId && time > start)
                    {
                        ok &= render (left + start, right + start, time - start);
                        start = time;
                    }
                    apply (e->param_id, time - start);
                    break;
                }
                default: break;
            }
        }
        ok &= render (left + start, right + start, frames - start);
        if (! ok)
        {
            std::fill_n (left, frames, 0.0f);
            std::fill_n (right, frames, 0.0f);
        }
        if (sliced)
            measureLoad (std::chrono::duration<double, std::milli> (std::chrono::steady_clock::now() - playingStart).count(), blockMs);
        if (block.out_events != nullptr)
            writeEvents (*block.out_events);
        sincePageUpdate += frames;
        if ((double) sincePageUpdate * 50.0 >= sampleRate && pageIsBehind())
        {
            sincePageUpdate = 0;
            host->request_callback (host);
        }
        return CLAP_PROCESS_CONTINUE;
    }

    bool pageIsBehind() const noexcept
    {
        return guiCreated.load (std::memory_order_relaxed)
               && std::any_of (forPage.begin(), forPage.end(), [] (const auto& flag) { return flag.load (std::memory_order_relaxed); });
    }

    // In process(), or in flush(), which never run at the same time
    void writeEvents (const clap_output_events& out)
    {
        while (const auto* e = outEvents.front())
        {
            bool sent = false;
            if (e->type == CLAP_EVENT_PARAM_VALUE)
            {
                clap_event_param_value event {};
                event.header = { sizeof event, 0, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_PARAM_VALUE, 0 };
                event.param_id = e->id;
                event.note_id = event.port_index = event.channel = event.key = -1;
                event.value = e->value;
                sent = out.try_push (&out, &event.header);
            }
            else
            {
                clap_event_param_gesture event {};
                event.header = { sizeof event, 0, CLAP_CORE_EVENT_SPACE_ID, e->type, 0 };
                event.param_id = e->id;
                sent = out.try_push (&out, &event.header);
            }
            if (! sent)
                return;
            outEvents.pop();
        }
    }

    void flush (const clap_input_events* in, const clap_output_events* out)
    {
        for (uint32_t i = 0, count = in != nullptr ? in->size (in) : 0; i < count; ++i)
        {
            const clap_event_header* header = in->get (in, i);
            if (header->space_id != CLAP_CORE_EVENT_SPACE_ID || header->type != CLAP_EVENT_PARAM_VALUE)
                continue;
            const auto* e = reinterpret_cast<const clap_event_param_value*> (header);
            if (setValue (e->param_id, e->value))
            {
                forAudio[e->param_id].store (true, std::memory_order_release);
                forPage[e->param_id].store (true, std::memory_order_release);
            }
        }
        if (out != nullptr)
            writeEvents (*out);
        if (pageIsBehind())
            host->request_callback (host);
    }

    // --- the page, main thread ----------------------------------------------------------------------------------------

    static bool text (clap_id id, double v, char* out, uint32_t size)
    {
        if (id >= paramCount)
            return false;
        if (id == volumeId)
            std::snprintf (out, size, "%.1f dB", v);
        else if (id == sustainId && (v <= 0.0 || v >= 1.0))
            std::snprintf (out, size, "%s", v <= 0.0 ? "Up" : "Down");
        else
            std::snprintf (out, size, "%.0f %%", v * 100.0);
        return true;
    }

    void sendValue (clap_id id)
    {
        if (hostWebview == nullptr)
            return;
        char shown[64] {}, message[128] {};
        text (id, value (id), shown, sizeof shown);
        const int length = std::snprintf (message, sizeof message, "value %u %.17g %s", (unsigned) id, value (id), shown);
        hostWebview->send (host, message, (uint32_t) length);
    }

    void updatePage (bool all)
    {
        for (clap_id id = 0; id < paramCount; ++id)
            if (forPage[id].exchange (false, std::memory_order_acq_rel) || all)
                sendValue (id);
    }

    // "hello", "begin <id>", "set <id> <value>" and "end <id>" come in, "value <id> <value> <text>" goes out
    bool receive (const void* buffer, uint32_t size)
    {
        const std::string message (static_cast<const char*> (buffer), size);
        char type[8] {};
        unsigned id = 0;
        double v = 0;
        const int fields = std::sscanf (message.c_str(), "%7s %u %lf", type, &id, &v);
        const auto is = [&type] (const char* name) { return std::strcmp (type, name) == 0; };
        if (fields < 1)
            return false;
        if (is ("hello"))
        {
            updatePage (true);
            return true;
        }
        if (fields < 2 || id >= paramCount)
            return false;
        if (is ("begin") || is ("end"))
            outEvents.push ({ (uint16_t) (is ("begin") ? CLAP_EVENT_PARAM_GESTURE_BEGIN : CLAP_EVENT_PARAM_GESTURE_END), id, 0.0 });
        else if (is ("set") && fields == 3 && setValue (id, v))
        {
            forAudio[id].store (true, std::memory_order_release);
            outEvents.push ({ CLAP_EVENT_PARAM_VALUE, id, value (id) });
            sendValue (id); // with its text
        }
        else
            return false;
        if (hostParams != nullptr)
            hostParams->request_flush (host);
        return true;
    }

    // --- state --------------------------------------------------------------------------------------------------------

    struct State
    {
        uint32_t magic = 0x504f4f43, version = 1; // "COOP"
        double values[paramCount] {};
    };
    static_assert (sizeof (State) == 8 + 8 * paramCount);

    bool save (const clap_ostream& stream) const
    {
        State state;
        for (clap_id id = 0; id < paramCount; ++id)
            state.values[id] = value (id);
        const auto* bytes = reinterpret_cast<const char*> (&state);
        for (size_t done = 0; done < sizeof state;)
        {
            const int64_t n = stream.write (&stream, bytes + done, sizeof state - done);
            if (n <= 0)
                return false;
            done += (size_t) n;
        }
        return true;
    }

    bool load (const clap_istream& stream)
    {
        State state;
        const State expected;
        auto* bytes = reinterpret_cast<char*> (&state);
        for (size_t done = 0; done < sizeof state;)
        {
            const int64_t n = stream.read (&stream, bytes + done, sizeof state - done);
            if (n <= 0)
                return false;
            done += (size_t) n;
        }
        if (state.magic != expected.magic || state.version != expected.version
            || ! std::all_of (state.values, state.values + paramCount, [] (double v) { return std::isfinite (v); }))
            return false;
        for (clap_id id = 0; id < paramCount; ++id)
        {
            setValue (id, state.values[id]);
            forAudio[id].store (true, std::memory_order_release);
        }
        if (guiCreated.load (std::memory_order_relaxed))
            updatePage (true);
        if (hostParams != nullptr)
            hostParams->rescan (host, CLAP_PARAM_RESCAN_VALUES);
        return true;
    }
};

Coopiano& self (const clap_plugin* plugin) { return *static_cast<Coopiano*> (plugin->plugin_data); }

// --- extensions -------------------------------------------------------------------------------------------------------

const clap_plugin_audio_ports audioPorts {
    [] (const clap_plugin*, bool isInput) -> uint32_t { return isInput ? 0 : 1; },
    [] (const clap_plugin*, uint32_t index, bool isInput, clap_audio_port_info* info)
    {
        if (isInput || index != 0)
            return false;
        *info = {};
        std::snprintf (info->name, sizeof info->name, "Output");
        info->flags = CLAP_AUDIO_PORT_IS_MAIN;
        info->channel_count = 2;
        info->port_type = CLAP_PORT_STEREO;
        info->in_place_pair = CLAP_INVALID_ID;
        return true;
    }
};

const clap_plugin_note_ports notePorts {
    [] (const clap_plugin*, bool isInput) -> uint32_t { return isInput ? 1 : 0; },
    [] (const clap_plugin*, uint32_t index, bool isInput, clap_note_port_info* info)
    {
        if (! isInput || index != 0)
            return false;
        *info = {};
        info->supported_dialects = CLAP_NOTE_DIALECT_CLAP | CLAP_NOTE_DIALECT_MIDI;
        info->preferred_dialect = CLAP_NOTE_DIALECT_MIDI; // the pedal comes as MIDI
        std::snprintf (info->name, sizeof info->name, "Notes");
        return true;
    }
};

const clap_plugin_params params {
    [] (const clap_plugin*) -> uint32_t { return paramCount; },
    [] (const clap_plugin*, uint32_t index, clap_param_info* info)
    {
        if (index >= paramCount)
            return false;
        const auto& spec = paramSpecs[index];
        *info = {};
        info->id = index;
        info->flags = CLAP_PARAM_IS_AUTOMATABLE;
        std::snprintf (info->name, sizeof info->name, "%s", spec.name);
        info->min_value = spec.min;
        info->max_value = spec.max;
        info->default_value = spec.value;
        return true;
    },
    [] (const clap_plugin* plugin, clap_id id, double* value)
    {
        if (id >= paramCount)
            return false;
        *value = self (plugin).value (id);
        return true;
    },
    [] (const clap_plugin*, clap_id id, double value, char* text, uint32_t size) { return Coopiano::text (id, value, text, size); },
    [] (const clap_plugin*, clap_id id, const char* text, double* value)
    {
        if (id >= paramCount)
            return false;
        if (id == sustainId && (std::strcmp (text, "Up") == 0 || std::strcmp (text, "Down") == 0))
        {
            *value = text[0] == 'D' ? 1.0 : 0.0;
            return true;
        }
        char* end = nullptr;
        const double number = std::strtod (text, &end);
        if (end == text || ! std::isfinite (number))
            return false;
        *value = std::clamp (id == volumeId ? number : number / 100.0, paramSpecs[id].min, paramSpecs[id].max);
        return true;
    },
    [] (const clap_plugin* plugin, const clap_input_events* in, const clap_output_events* out) { self (plugin).flush (in, out); }
};

const clap_plugin_state state {
    [] (const clap_plugin* plugin, const clap_ostream* stream) { return self (plugin).save (*stream); },
    [] (const clap_plugin* plugin, const clap_istream* stream) { return self (plugin).load (*stream); }
};

const clap_plugin_latency latency { [] (const clap_plugin* plugin) { return self (plugin).reportedLatency; } };

const clap_plugin_render render {
    [] (const clap_plugin*) { return false; },
    [] (const clap_plugin* plugin, clap_plugin_render_mode mode)
    {
        self (plugin).offline.store (mode == CLAP_RENDER_OFFLINE, std::memory_order_relaxed);
        return true;
    }
};

constexpr uint32_t editorWidth = 480, editorHeight = 240;

bool isWebview (const clap_plugin*, const char* api, bool isFloating)
{
    return ! isFloating && std::strcmp (api, CLAP_WINDOW_API_WEBVIEW) == 0;
}

bool editorSize (const clap_plugin*, uint32_t* width, uint32_t* height)
{
    *width = editorWidth;
    *height = editorHeight;
    return true;
}

const clap_plugin_gui gui {
    isWebview,
    [] (const clap_plugin*, const char** api, bool* isFloating)
    {
        *api = CLAP_WINDOW_API_WEBVIEW;
        *isFloating = false;
        return true;
    },
    [] (const clap_plugin* plugin, const char* api, bool isFloating)
    {
        const bool ok = isWebview (plugin, api, isFloating);
        self (plugin).guiCreated.store (ok, std::memory_order_relaxed);
        return ok;
    },
    [] (const clap_plugin* plugin) { self (plugin).guiCreated.store (false, std::memory_order_relaxed); },
    [] (const clap_plugin*, double) { return false; },
    editorSize,
    [] (const clap_plugin*) { return true; },
    [] (const clap_plugin*, clap_gui_resize_hints* hints)
    {
        *hints = { true, true, true, editorWidth, editorHeight };
        return true;
    },
    [] (const clap_plugin*, uint32_t* width, uint32_t* height) // keeps the shape, half to four times the size
    {
        const double scale = std::clamp (std::min (*width / (double) editorWidth, *height / (double) editorHeight), 0.5, 4.0);
        *width = (uint32_t) std::lround (editorWidth * scale);
        *height = (uint32_t) std::lround (editorHeight * scale);
        return true;
    },
    [] (const clap_plugin*, uint32_t, uint32_t) { return true; },
    [] (const clap_plugin*, const clap_window*) { return true; },
    [] (const clap_plugin*, const clap_window*) { return false; },
    [] (const clap_plugin*, const char*) {},
    [] (const clap_plugin*) { return true; },
    [] (const clap_plugin*) { return true; }
};

const clap_plugin_webview webview {
    [] (const clap_plugin*, char* uri, uint32_t capacity) -> int32_t
    {
        constexpr const char page[] = "/ui/index.html";
        if (uri != nullptr && capacity > 0)
            std::snprintf (uri, capacity, "%s", page);
        return (int32_t) sizeof page;
    },
    [] (const clap_plugin*, const char*, char*, uint32_t, const clap_ostream*) { return false; }, // it is in the bundle
    [] (const clap_plugin* plugin, const void* buffer, uint32_t size) { return self (plugin).receive (buffer, size); }
};

// --- plugin -----------------------------------------------------------------------------------------------------------

const char* const features[] = { CLAP_PLUGIN_FEATURE_INSTRUMENT, CLAP_PLUGIN_FEATURE_SYNTHESIZER, "piano",
                                 CLAP_PLUGIN_FEATURE_STEREO, "physical modelling", "free and open source", nullptr };

const clap_plugin_descriptor descriptor {
    CLAP_VERSION_INIT, pluginId, "coopiano", "Peter Cooper", "https://github.com/peterc/coopiano", "", "", COOPIANO_VERSION,
    "A physically modelled piano: hammer, strings, soundboard, sympathetic resonance and room", features
};

const void* extension (const clap_plugin*, const char* id)
{
    const std::pair<const char*, const void*> all[] = {
        { CLAP_EXT_AUDIO_PORTS, &audioPorts }, { CLAP_EXT_NOTE_PORTS, &notePorts }, { CLAP_EXT_PARAMS, &params },
        { CLAP_EXT_STATE, &state }, { CLAP_EXT_LATENCY, &latency }, { CLAP_EXT_RENDER, &render }, { CLAP_EXT_GUI, &gui },
        { CLAP_EXT_WEBVIEW, &webview }
    };
    for (const auto& [name, pointer] : all)
        if (std::strcmp (id, name) == 0)
            return pointer;
    return nullptr;
}

const clap_plugin* createPlugin (const clap_host* host)
{
    auto* p = new (std::nothrow) Coopiano();
    if (p == nullptr)
        return nullptr;
    p->host = host;
    p->plugin = {
        &descriptor, p,
        [] (const clap_plugin* plugin) { return self (plugin).init(); },
        [] (const clap_plugin* plugin) { delete &self (plugin); },
        [] (const clap_plugin* plugin, double rate, uint32_t, uint32_t maxFrames) { return self (plugin).activate (rate, maxFrames); },
        [] (const clap_plugin* plugin) { self (plugin).deactivate(); },
        [] (const clap_plugin*) { return true; },
        [] (const clap_plugin*) {},
        [] (const clap_plugin* plugin) { self (plugin).reset(); },
        [] (const clap_plugin* plugin, const clap_process* block) { return self (plugin).process (*block); },
        extension,
        [] (const clap_plugin* plugin)
        {
            if (self (plugin).guiCreated.load (std::memory_order_relaxed))
                self (plugin).updatePage (false);
        }
    };
    return &p->plugin;
}

const clap_plugin_factory factory {
    [] (const clap_plugin_factory*) -> uint32_t { return 1; },
    [] (const clap_plugin_factory*, uint32_t index) -> const clap_plugin_descriptor* { return index == 0 ? &descriptor : nullptr; },
    [] (const clap_plugin_factory*, const clap_host* host, const char* id) -> const clap_plugin*
    { return std::strcmp (id, pluginId) == 0 ? createPlugin (host) : nullptr; }
};
} // namespace

extern "C" CLAP_EXPORT const clap_plugin_entry clap_entry {
    CLAP_VERSION_INIT,
    [] (const char*) { return true; },
    [] {},
    [] (const char* id) -> const void* { return std::strcmp (id, CLAP_PLUGIN_FACTORY_ID) == 0 ? &factory : nullptr; }
};
