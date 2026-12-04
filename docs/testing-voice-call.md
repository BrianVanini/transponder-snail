# Testing a Voice Call (two boards)

How to check voice streaming (`firmware/main/voice.c`): hold PTT on one snail, talk, and hear it on the other snail's top speaker. The call flow itself (ring, answer, hang up) is tested in `testing-call-state-machine.md`; do that first if anything there looks wrong.

## 1. Setup

- **Both boards fully wired:** mic (I2S0) and amp + top speaker (I2S1) as in `breadboard-setup.md` section 8, plus PTT (IO32) and hook (IO33). Check each board alone first with `AUDIO_TEST 3` (`testing-mic-and-amp.md`): if you hear yourself in loopback, the mic and amp are fine.
- **Flash both boards with `AUDIO_TEST 0`** (normal firmware) in `firmware/main/main.c`. Keep both serial monitors open side by side.
- **Put the boards in different rooms** (or at least far apart). Otherwise you hear yourself through the air as well as through the radio, and the two can squeal.
- Volume: `CALL_VOLUME` in `main.c` (default 80, the level that worked in loopback).

## 2. The test

1. Lift the top on A, press PTT → B rings. Lift the top on B → both print `[call] ... -> CONNECTED`.
2. **Hold PTT on A and talk.** A prints `Talking...`, B prints `A is talking`. After a short delay (~0.1–0.2 s) you should hear your voice on **B's top speaker**.
3. Release PTT on A. A prints `Listening...`, B prints `A stopped`; B goes quiet.
4. Do the same from B to A.
5. Set either top down → both go back to IDLE, and no more audio plays.

It's half-duplex like a walkie-talkie: only one side talks at a time. If both hold PTT, neither hears the other.

## 3. The stats line

While someone is talking, **each board prints one line per second**:

```
audio: sent 80 (failed 0) recv 0 played 0 lost 0 underruns 0 | peak sent 1234 played 0
```

| Field | Meaning | Good value |
|---|---|---|
| `sent` | voice packets we sent this second (talker) | ~80 |
| `failed` | packets the radio could not deliver (no ACK from the peer, or send queue full) | 0, a few is OK |
| `recv` | voice packets we received this second (listener) | ~80 |
| `played` | voice packets actually written to the amp this second (listener) | ~80, same as `recv` |
| `lost` | packets missing in the sequence numbers (never arrived, or arrived while the buffer was full) | 0, a few is OK |
| `underruns` | times the speaker ran out of audio while the peer was still talking (you hear a gap) | 0 |
| `peak sent` | loudest sample we sent this second (talker), out of 32767 | quiet room: under ~200; talking: thousands |
| `peak played` | loudest received sample written to the amp this second (listener), out of 32767 | same as the talker's `peak sent` |

The peaks tell you **where silence comes from**: `peak sent` near 0 while you talk = the mic gives silence (check mic wiring, run `AUDIO_TEST 2`). `played` > 0 with a high `peak played` but nothing heard = the problem is on the amp/speaker side (amp wiring, top speaker, run `AUDIO_TEST 1`).

So the talker shows `sent 80 ... recv 0` and the listener shows `sent 0 ... recv 80 played 80`. One packet = 100 samples = 12.5 ms of voice, so 80 packets = 1 second.

## 4. Troubleshooting

| Symptom | What to check |
|---|---|
| **Silence** on the listener | Look at the listener's `recv`. **0** = no packets arriving: are both CONNECTED? Does the talker show `sent 80`? Large `failed` on the talker = radio problem. **~80** = packets arrive, so it's the playback side: amp wiring, top speaker, run `AUDIO_TEST 1` (beep) on that board. |
| Talker shows `sent 0` | PTT not seen as held (check `Talking...` printed), or mic missing (run `AUDIO_TEST 2`). |
| Voice arrives but is silent / very quiet | Talker's mic: run `AUDIO_TEST 2` on it. Raise `CALL_VOLUME` on the listener. |
| **Choppy / gaps** | `lost` or `underruns` above 0. Move the boards closer, keep them away from metal and the WiFi router, check `failed` on the talker. |
| **Squeal** (feedback) | The listener's speaker is reaching the talker's mic through the air. Move the boards apart (different rooms), lower `CALL_VOLUME`. |
| **Buzz / hum** | Loose amp or speaker wire, or a bad GND. Check `breadboard-setup.md` section 8. A steady buzz only while talking = power noise: try a different USB cable/port. |
| Call drops after ~5 s | The other board runs old firmware without the keep-alive. Flash both. |

## 5. How it works (short)

- Mic runs at 16 kHz; the talker averages each pair of samples → **8 kHz, 16-bit**, and sends **100 samples (12.5 ms) per ESP-NOW packet**, 80 packets a second, only to the peer of the call.
- The listener waits until **5 packets (~60 ms)** are buffered before playing (jitter buffer), turns 8 kHz back into 16 kHz, and plays it on the amp. If it runs dry it goes quiet and buffers 5 packets again.
- Audio received while you are talking yourself is thrown away (half-duplex).
