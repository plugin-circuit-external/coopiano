# coopiano

A WCLAP port of [coopiano](https://github.com/peterc/coopiano) by Peter Cooper (MIT, commit bba9e06; it has no releases). It is not an
official build. The original is a program for macOS without an editor. The CLAP wrapper and the page are ours, the changes to the engine
started from [open-webclap](https://github.com/andremichelle/open-webclap)'s by André Michelle (MIT, commit 006dc71).

Build: `scripts/build-port.sh ../coopiano` in `circuit-forge`. No submodules are needed.

## Sample rates

44.1, 48, 88.2 and 96 kHz. At any other rate, such as 22.05 or 192 kHz, `activate` fails. That is the original's limit. The engine always
runs at 44.1 kHz.

## Strikes, with and without threads

Each of the 11176 pairs of key and velocity needs a solution of the hammer's contact. The original solves all of them before it starts.
Here that happens while the plugin runs, the most useful ones first. Until a strike is solved, the nearest velocity that is there sounds,
at most 8 of 127 away. In offline rendering each note has its exact strike.

- With a thread, every velocity soon has a solved one within 2, and what was played stays.
- Without one (a web page that isn't isolated, or a host with a single audio thread) the audio thread solves a little in each block. Eight
  velocities of each key are kept for good, about 7 seconds after the start. Some 1500 others fit beside them in 12 MB. When that is full,
  a new strike takes the place of the oldest one, which sounds with a neighbour's when it is next played, and is solved again.
- In those first 7 seconds a note can have no neighbour yet. It then comes late: one alone by 8 blocks of 128 at 48 kHz (21 ms), the last of
  88 keys struck at once by 0.9 seconds. More than 256 such notes waiting at a time are not kept.

`tests/strikes.cpp` plays all pairs in a program that can't start a thread, live and offline.

## CPU

One thread, blocks of 128, measured as CPU time on a busy Apple Silicon Mac in Node, share of the time a block has:

| Scene | mean | 99 % of the blocks below | worst | late |
|---|---|---|---|---|
| 48 kHz, pedal held, 264 strikes | 43 % | 63 % | 82 % | 0 of 9280 |
| 48 kHz, random playing | 24 % | 45 % | 77 % | 0 of 8000 |
| 96 kHz, pedal held, 264 strikes | 56 % | 81 % | 103 to 104 % | 1 of 9280 |
| the same with all strikes solved before | 51 % | 79 % | 98 to 109 % | 0 to 1 of 9280 |
| 96 kHz, random playing | 40 % | 65 % | 88 to 93 % | 0 of 8000 |

Solving takes up to a sixth of a block, a quarter while a note waits, and less when playing needs the time. What remains at 96 kHz with the
pedal held is the piano itself: with all of its 160 voices there is no reserve in single blocks of 128, over eight blocks the worst mean is
76 %. A slower computer needs larger blocks or 48 kHz.

## The sound is not bit-identical

The body's convolution is spread over the block and adds in another order than the original's. A piece of 60 seconds with 66 voices, pedal
and all velocities differs from it by at most -190 dB of the peak at 44.1 kHz and -166 dB at 48 kHz.

## Licences

There are no samples, soundfonts, fonts or pictures: the piano is calculated and the page is drawn.

Not tested: a DAW, a real keyboard, long sessions, a thread sanitizer (it doesn't run on our Mac).
