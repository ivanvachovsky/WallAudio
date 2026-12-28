# Next batch of changes (collect first, then build together; Ivan, Dec 22)

## Agreed (built Dec 22 in 0.11.0 / Bluetooth 0.1.6; each still to be confirmed on the real unit)
1. Bluetooth: holding + keeps the current phone connected and playing; switch over only when a new phone has
   finished pairing; if nobody pairs in 2 minutes nothing changes. (bt-receiver: ZL_PAIR drops s_peer today.)
2. Amplifier sleeps after 5 minutes without sound (saves about 7 W per box) and wakes by itself when sound arrives
   from any source: no lost start of the song, no pop. Room on/off and lights unaffected.
3. Never clip the amplifier: full-scale digital asks for about 71 V peak but the 48 V supply gives about 47, so anything above
   about -3.6 dBFS clips in the amplifier (loud passages, worst with an EQ bass boost). Cap the output from the measured
   supply voltage and add a gentle limiter.

## To verify on hardware
- Heat: about 7 W at 48 V just being on (0.15 A); expected about 4 W (TI: 2.5 W power stage at 51 V, plus about 1.5 W for the
  12 V rails) plus roughly 1 W for the processors. Volume hardly matters. Bench, plate held on with paste, both sides in air:
  board sensor 55 C after 14 min, plate front "warm to hot". In a wall only the front cools.
- When the unit is opened for the thermal pad: amplifier on 3 min without music, power off, touch the four coils
  (L1-L4, SRP1038A-100M). Estimate: ripple 2.7 A pp, 0.3-0.5 W core loss each.
- After the pad: repeat the heat test with the plate screwed on, in a real wall box, at least 1 hour.

## Before the 30-unit order (hardware)
- Find a lower-loss output coil for the same footprint (ferrite, or 15 uH + 680 nF, which TI also uses), check JLC stock, and prove it on one
  prototype board first. Fallback: 36 V supply (recheck Cat5 current).

## Verified on the first real unit with 0.11.0 (Dec 22, room off, internal recording)
- Limiter: 0 dBFS tone at volume 100 leaves at -4.0 dBFS (ceiling from 48.1 V), harmonics at least 127 dB below the tone. The digital path is clean
  for tones; poor sound must come from elsewhere (source/decoder, DAC, amplifier, speakers, EQ or level). 
- Both chips updated over the network, no Bluetooth reflash at start.
- Still to confirm by ear/hand: microphones, amplifier sleep and wake, pairing a second phone while the first plays.

## 0.11.1 (Dec 22)
- Lights style was stored but never drawn. Now: level bar (green/amber/red from the left), centre (blue to cyan, outwards), soft glow. Dark when
  silent, muted or room off. Volume bar, microphone colour, pairing and fault still take over the line. To confirm on the real unit.

## 0.11.2 (Dec 22)
- Light styles move exactly like the VU needles on the page (Ivan: the bar was always in the red). Red only above 0 VU. Same scale and damping as
  index.html: change both together.

## 0.11.3 (Dec 22)
- Level bar approved by Ivan ("perfect"): do not change. Centre: left half = left channel, right half = right channel, after the balance slider.
  Soft glow: whole line in one candle amber, swelling slowly with the music.

## 0.11.4 (Dec 23)
- New light style Equalizer: two lights per band, bass left, colour = gain (blue down, green 0, yellow to red up); shown while music plays and 10 s after
  a change. In this style only, with the room on: hold + / - steps to the next / previous sound preset, first after 2 s and then every 2 s; the 2 s functions
  (pairing, microphones) need another style or room off. Both held still switches the room. Volume taps and mute unchanged.
- The Custom curve is kept when another preset is chosen (it used to be lost); it joins the key scrolling once it exists.

## 0.11.5 (Dec 23)
- Equalizer key scrolling confirmed on the unit (log: 6 presets, about 2.2 s apart).
- Microphone test plays the recording on the box's own speakers (or in the browser), with a waveform and a moving line. Before, it only played on the
  computer showing the page. First recordings: both sides about -60 dB with speech, matched within 1 dB, correlation 0.90.

## 0.12.0 (Dec 23): voice step 2, talk through the box
- Spec approved by Ivan Dec 23. The box is an ESPHome-style voice satellite (TCP 6053, _esphomelib mDNS); the Hub connects to it. Talk button on the page.
  Microphones only if the key switched them on; that setting now survives a restart. Files: voice_core.c (portable), voice.c, micdsp.c.
- Tests: tests/voice_test.py runs voice_core.c against aioesphomeapi (the Hub's own library): 23 checks. tests/micdsp_test.c.
- Not encrypted yet: voice goes in the clear inside the home network. Before selling: ESPHome noise encryption (libsodium is already in third_party).
- Next: step 3 wake word on the box (microWakeWord, model partition), step 4 listening over music (echo cancellation).

## Voice step 2 confirmed (Dec 23, 10:30)
- The Hub (Home Assistant 2026.7.2) connected; "What time is it" was heard and answered through the box. Added by address by Ivan's Zumungo agent.
- Two assistant and two wake-word selects per box: made by the Hub for every voice satellite (its esphome select.py), not by our firmware. Leave the second ones.
- Zumungo side, not ours: Find hides the voice service because the MAC already has a card; the answers use the Hub pipeline's voice, not the Dots' house voice.
- Watch before the wake word: least free internal memory so far 5 kB. Move buffers to PSRAM first.

## 0.13.0 (Dec 23): voice step 3, wake word
- microWakeWord models on the box (ww_core.cpp on TensorFlow Lite Micro + esp-nn; vendored in third_party, Apache-2.0). tests/ww_host.cc: 48 comparisons with
  the reference (pymicro-wakeword) on its own recordings, biggest difference 0.023, every wake word found.
- The detector gets plain sound +24 dB; automatic gain lowers its scores, so that is used only for the sentence.
- The model is NOT in the firmware or this repository: each box gets it from its page (Voice, Load a wake word) into the "model" partition.
  Ivan's model: "Hey Zumungo" r2d, cutoff 0.88, for his own boxes only. Never publish it. Retraining: the setup on .36.
- Works with the room off (the amplifier wakes for the answer only). The phrase is sent to the Hub, which lets one satellite answer.
- Next: step 4, hearing the wake word over music (echo cancellation).

## 0.13.1 - 0.13.3 (Dec 23)
- "Hey Zumungo" confirmed on the unit: calls scored 0.73 to 0.92 against the model's 0.79. Limit adjustable on the page (40 to 99 %), with the last 8 calls shown.
- The first three tries after loading the model failed; not reproduced (reloading and 16 minutes of running both kept working). Near misses are logged.

## 0.13.4 (Dec 23)
- Chime made audible: two bell notes about as loud as a spoken answer, never below the level of 45 % volume, and held back 0.35 s when the amplifier was asleep.
  Play button on the page.

## Found Dec 23 (second unit, first with plate + plastic buttons)
- Buttons: both read as pressed permanently once assembled (serial log: "both keys held 10 s at power-up: factory reset", 3 times in a row). The printed key + switch stack has no slack (nub 0.25 on a 1.5 switch in a 1.7 gap). Confirm with the buttons left out and check the 1.7 mm shim stack; then shorten the nub.
- Firmware: buttons stuck at power-up cause an endless factory-reset loop. Reset once only, then boot normally and report the stuck button on the settings page.

## Wake word, measured Dec 23 with Ivan's voice (13 usable calls at 3 ft / 10 ft / far; box 5F09, model limit 79%)
- Best scores %: near 97 99 84 41 98, mid 93 97 88, far 96 99 68 44 35. At 79%: 9 of 13; at 60%: 10; at 40%: 12.
- Loudness (gain x4..x64), step alignment and a longer noise lead-in change almost nothing. Distance is not the cause.
- Speed is: the same weak recordings stretched to 1.3x length score 93 (was 41), 78 (68), 67 (44), 86 (35). The model wants the phrase said slower.
- False alarms at 79%: none in 10 h in a quiet room; one event above 25% in the same time.
- Limit set to 40% on box 5F09 for a trial. If it wakes by mistake: raise it, and either score a slowed copy of the sound as well, or retrain with faster speech and his own recordings.
- Mic test page: the detector runs between two recordings; switch it off during a scripted test.
- The detector self-test (/api/wakeword/test) starved the idle task when used back to back: 3 watchdog restarts, box went to safe mode. Fixed in the source (it yields now), goes out with the next release after 0.13.4.

## Heat after reassembly (Dec 23, 11:46 PM, box 5F09, radar just fitted)
- Nearly idle (volume 5, about 9 W): board 34 -> 66.5 C in 100 s, then the chip's own fault (#1); it never passed 57 C with paste and the plate clamped. Heat path to the plate is lost (washers without a thermal pad?).
- The room was found off with one over-temperature warning counted: most likely the heat watch running in the browser tab did that. The box itself must do it: room off at 70 C on the board or after repeated warnings, say why on the page and to Zumungo, and stay off until it has cooled.

## Faceplate plastic (Dec 24)
- Unit .20 carries faceplate B (washers, rimmed radar cover, buttons): works. No thermal pad yet: keep the room off.
- LED cover v1 slid 1-2 mm sideways (Ivan). v2: 0.3 mm gaps and two posts outside the first and last line LED; play now +-0.25 mm. Buttons unchanged.
- Black pad v1 was wrong (it would have sat on the capacitors); v2 (tools/print_ledcover.py) printed in Bambu TPU 95A HF black and tested Dec 24: fits. TPU goes to the left nozzle from the external spool, never through the AMS.

## 0.14.0 (Dec 24): keys and lights as Ivan specified
- Room off = everything dark, box fully alive. Any press switches it on with volume and settings as they were. First click shows the volume, the next ones change it; bar 10 s, then a 1.5 s fade. Double click +: next light style (shown for 6 s even without music). Double click -: dark. Lights follow the room light (setting = brightness at about 30 lx behind the plastic; the lights' own share on the sensor, 0.28 lx per %, is taken off: measure again with the black pad in).
- Heat protection in the box: off at 70 C, or on a chip fault above 55 C; back at 50 C. Stuck keys: ignored until released, factory reset only once.
- tests/keys_test.py: keys and brightness with a simulated finger and clock.
- Installing 0.14.0 over 0.13.4 with the wake word listening ended in a watchdog restart half-way (old firmware kept, no harm); worked with the wake word switched off. The update handler now yields: goes out with the next release.

## 0.14.1 (Dec 24)
- Double click stopped working after one round: while the volume bar showed, every click was volume and kept the bar alive. Now two quick clicks are always a double click (the volume is put back), one or three and more are volume. Update handler yields.

## 0.14.2 (Dec 24)
- Double click still missed: Ivan's own clicks are 210 to 450 ms apart (release to release), 650 ms between pairs; the limit was 450 ms and the style came half a second late. Now 650 ms, the style changes at the second click, goes back if the clicks go on evenly (volume), and dark is confirmed by the line closing towards the middle.

## 0.14.3 (Dec 24)
- The double clicks of 0.14.2 were recognized (8 of 8 in the record) but not seen: putting the volume back counted as a volume change and brought the bar back over the new style for 10 s. Fixed, and the light task's volume watch is now part of tests/keys_test.py. Style preview without music 10 s.

## 0.14.4 (Dec 24)
- Equalizer light style stays on as long as the room is on; it needs no music (it went dark after 10 s like the previews).

## Light sensor behind the plastic (Dec 24)
- With the soft pad in, the lights no longer shine on the sensor (OWN_LUX about 0), but the 1.6 mm hole gives it a narrow view: 26 lx by day, 18 to 468 when somebody moves in front. LED cover v3: closed 0.6 mm translucent window instead of the hole.
- After v3 is fitted: measure against a real meter, build the factor in (all units have the same plastic) with a correction field on the settings page, move the brightness curve to true lux (the old anchor 30 was about 90 real), set OWN_LUX again.

## Heat test, box .20 with ARCTIC TP-3 1.0 mm and printed 1.7 mm washers (Dec 24, 9:10 PM)
- First try: chip fault at once, 3 times, at 42 C: a connector was not seated (Ivan fixed it). Then no faults.
- Idle, volume 5, 7 to 8 W, open on the bench: board 28 -> 45.5 C in 90 s, 62 C at 7 min, 66.6 C at 11 min, heading for about 70. Faceplate only lukewarm; the SHT40 next to it read 66 C. So the heat stays in the board: pad hardly pressed. Suspect the board bows away from the plate in the middle (screws only at the corners; radar rim, pad rings and buttons push it off) and the chip is lower than 1.2 mm. Next: look at the pad imprint; 1.5 mm pad if it shows light contact.
- The room temperature reading (SHT40) is useless when the amplifier heats the board: needs thinking.

## Dull sound, measured Dec 24, 10 PM (Bluetooth, EQ Flat, volume 53)
- Digital path is right: stereo (correlation 0.6 to 0.7 on a stereo song, 1.000 on an old mono one), DEMP and FLT tied low.
- With the mono song, own left microphone against the output, 125 / 200 / 315 / 500 Hz: both speakers 9 18 28 27, left alone 13 25 32 31, right alone 9 15 28 25 dB. Both together are quieter than one alone: the two speakers work against each other. Likely one speaker's + and - swapped (or a channel inverted on the board: check with a meter / battery if swapping one speaker does not cure it).
- Right microphone is about 40 dB quieter than the left one on this unit with faceplate B: hole or sound path blocked? Raise after the sound is settled.
- Settled temperature: 62 C on the board at 7.5 W, screws tightened with a tool; plate almost too hot to touch. Next: 36 V supply test.

## Dull sound, second look (Dec 24, 10:50 PM): earlier microphone figures are void
- The LEFT microphone of .20 gives garbage: -7 dBFS all the time, clipped, average -17853, also in silence. The figures of 10 PM came from it and prove nothing. The RIGHT one is healthy (-79 dBFS in silence, not "40 dB too quiet").
- Right microphone, tones 160 / 250 / 400 Hz, volume 43: left -57.1 -63.8 -61.9, right -52.3 -58.6 -57.2, both -57.7 -61.6 -63.7 dB. Angle between the speakers 155 / 137 / 163 degrees: opposite polarity, now on valid data (as wired at 10:38 PM).
- Distortion, left speaker, 1 kHz: second harmonic 67 dB below the tone (0.04 %). Right speaker not measured: the recorder failed while a tone played ("microphone recording failed", mic.c record(), i2s read), also with the wake word off. To fix.
- Wake word averages both microphones: with the left one broken it is deaf on this unit. Self-check wanted: spot a dead or stuck microphone, warn on the page and use the good one alone.
- Left microphone: was fine Dec 23 (within 1 dB). Check soft pad / plastic pressing on it, joint, data line.

## Plastic and microphones, settled (Dec 25)
- Dec 24, 11 PM: left microphone healthy again with the black pad v2 left out. Its stiff ring pressed on the board behind the microphone (or a string of plastic in its 2 mm hole). Speakers after Ivan's swap: opposite polarity, proven with docs/test/polarity.mp3 (7 tones, both the same way 1 to 17 dB weaker than one turned round): original wiring was right, swap to be undone. The first cause of the dull sound is still open.
- Pad v3 + LED cover v4 (print_ledcover4.py), a matching pair: pad thinner than the gap, six bending strips, nothing on the board within 4 mm of a microphone, whole status LEDs free, funnels, window for the light sensor. Fitted Dec 25: both microphones within 1 dB, "Hey Zumungo" heard, presence light white again (was purple: v2 hole). Pads v2 (7) are scrap.
- Radar cover stays 3.7 mm (half a wave at 24 GHz): thinner reflects more. Ivan agreed.
- To do: left microphone again when hot; lux calibration behind the new window; 5 sets of pad v3 and cover v4.
- NO firmware workaround for a bad microphone (Ivan: do not hide faulty hardware).

## Full sound test, box .20 (Dec 25, 3:15 to 3:42 PM), report: claude.ai/artifact/D7SH814uLQtbFdJvcc58Y9
- Speakers and amplifier healthy: 100 Hz to 7 kHz within 6 dB, little below 80 Hz; THD under 1.4 % (vol 70) and 3 % (vol 88) above 80 Hz; limiter never acted; 64.6 C after 4 min at volume 80; polarity right (as wired at 3:02 PM).
- LEFT MICROPHONE (U6) FAILS HOT, also with pad v3: cold -86 dB in silence, at 61 C -7 dB garbage, after a restart -43 dB and 5 to 18 dB less sensitive. The pad was not the cause. Check U6 joints; try unit .2 hot. No firmware workaround.
- Web radio with a fast server uses up the internal memory (23 bytes free; 64 dynamic Wi-Fi RX buffers + 64 kB TCP window): gaps in the sound, mDNS errors. To fix: smaller window / fewer buffers for the radio, keep a reserve.
- 0.14.5: the recorder needs no memory while music streams in. A restart in the first minutes after an update rolls back to the old version (by design; do not restart before it is confirmed).
- Radio player runs up to 600 ppm fast when the server sends faster than real time (servo): look at it.

## 0.15.0: input level (Dec 25, Ivan: "I would control this on pre-amp level")
- level_core.c (BS.1770 loudness, long average, -14 LUFS, -12..+6 dB, tests/level_test.c) before EQ, needles and volume; level.c remembers 60 stations / sources, /api/input {auto, trim_db}; page: Sound, "Input level", Auto or by hand per kind of source.
- Measured first: Breakz.FM -11 dB RMS, peaks -1.2 dBFS, needle in the red 80 % of the time.
- Fast memory was down to 3 kB on an ordinary station: pieces over 512 bytes and mDNS now go to the PSRAM. Check on the box: heap_internal idle / station / fast file, and the ten music-like recordings for gaps.
- Not in Home Assistant yet.
- On box .20 (Dec 25, 11:05 PM), Breakz.FM: -8.4 LUFS, input -5.6 dB after 21 s, -5.1 dB after 67 s; needle: average -16.7 dB (0 VU is -16), in the red 37 % of the time (was 80 %), at the stop 4 % (was 68 %). Fast memory while playing 18 to 30 kB (was 3 kB), idle 30 kB. Still to test: gaps with a fast server (needs silence).
- 0.15.1: target -18 LUFS instead of -14 (range -15..+6 dB): measured on Breakz.FM, the louder channel was above 0 VU 60 % of the time; 4 dB less gives 2 %.
- 0.15.2: the input level is LOCKED after the first minute of a new station (known ones start locked at the remembered level) until another station or source is chosen, or after a minute of nothing: no effect at all on dynamics (Ivan asked). Measuring goes on for the next time.

## Spotify works: Soloist (official) in Music Assistant 2.10.11 -> box (Dec 26, midnight; Ivan set it up)
- Built-in cspot: not configured on .20; Spotify refuses audio keys to unofficial players for newer accounts. Audit findings are right (null checks in TrackQueue.cpp / AccessKeyFetcher.cpp, id/secret saved unchecked): fix or remove cspot.
- Stutter: Music Assistant's preferred protocol for the box is AirPlay (default) -> realtime UDP. Measured 9 to 12 % of packets missing, 39 % while the page was polled every 0.4 s; 4 to 7 holes a second. CONFIG_LWIP_UDP_RECVMBOX_SIZE=6 is far too small for Wi-Fi bursts: try 64 and LWIP_SO_RCVBUF=y (then queue_max means something). Sendspin (TCP, seconds of buffer) is the better path: ask Ivan before changing it in Music Assistant.

## Dec 26 - stutter on Sendspin (0.15.3)
- Three of three "Lost sync (~94 ms)" events fell on "zc_recent: played ...": saving the song to flash stops the chip ~0.1 s, as long as the sink ring.
- Fix: recent plays, volume/sound/lights and learned input levels are written only when nothing is heard (pause, gap between songs), at a restart, or after 15 min (settings only).
- AirPlay: UDP receive queue 6 -> 64 packets, SO_RCVBUF on (was losing 9-12 %). To be verified on the box.
- 0.15.3 on .20, Dec 26 08:43-08:55, Sendspin: 3 song saves, 0 skips (before: 4 of 4 skipped). Fix confirmed over 12 min.
- CORRECTED: the skip at 201.5 s was not the light style. audio_set_eq already ignores unchanged bands; the sound preset really changed then (4 -> 5), its design takes 128 ms and cost ~60 ms of music.
- OPEN: 0.5 s resync at one song start (289.5 s); watch whether it repeats, our side or Music Assistant's.
- CLOSED: box offline overnight = Ivan switched it off at bedtime. AirPlay queue still untested.
- 5 h of Spotify over Sendspin, Dec 26 08:41-13:32, no restart. /api/log holds only the last ~15 min: 2 skips of ~90 ms at one song start (16690 s), right after a waiting save (level remembered 16655 s) -> probably the deferred save itself, done in the gap between songs. Other song change clean.
- Music Assistant log 13:23:17: Spotify source stalled 20 s ("no audio for 20s"), it skipped to the next track (Offenbach Barcarolle). Not the box: ring stayed full.
- 0.15.4: log 128 kB PSRAM (/api/log = last 12 kB, ?all=1 = everything), routine lines left out; skips and skips_ms since the start in /api/state playback; saves wait for a real pause (5 s without sound; settings at the latest after 15 min).
- 0.15.5: + and - together, short = pause / play (was mute; muted from the page: the press brings the sound back). The light line closes / opens. After a power-off there is no "last source", so the press does nothing until something has played once.
- LATER: ideas he may want: "Hey Zumungo, pause" (brief for Zumungo), radar pause when the room is empty.
- 0.15.5 tried by Ivan: "works". 0.15.6: key lights purple while paused (blue on, dark room off, yellow muted, purple paused). Muted wins over paused. Sendspin does not tell pause from "queue finished", so a finished queue is purple too.
- 0.15.7: Auto input level for Internet radio only. Everything else 0 dB unless set by hand (Ivan: Lohengrin prelude lost its quiet parts at -4.2 dB, learned from louder songs).
- 0.15.8 (handoff from the Zumungo music session): 10 "EQ <f> Hz" dB sliders over MQTT, eq_<f> in the state, <base>/eq_<f>/set. Designing a curve no longer uses doubles and sines (was 128 ms on core 0 at top priority: the music skipped at every sound change). 9,000 curves compared with the old way: at most 0.12 dB apart at a slider, 0.48 dB anywhere.
- 0.15.8 on .20, Dec 26 17:00: sound presets changed 4 times from Zumungo with music playing: 5 ms each (was 128), no skip.
- 0.15.9: key and status lights flashed now and then (not the bar). Presence, Wi-Fi, mute and pause were steady for 32 s, so it is not a real state. Suspect: light data sent in 64-symbol pieces, refilled by interrupt within ~60 us; a late refill spoils the rest of the chain for one picture. Now the whole chain by DMA. To be confirmed by eye.
- 0.15.10: Auto and the slider are back for every source; each kind of source remembers its own choice. Start: Auto for radio, 0 dB by hand for the rest.
- 0.15.11: input level sits right under the volume. Blinking lights, two causes treated: (1) mine from 0.15.6: "paused" purple after 2 s without music, but Music Assistant leaves 2-4 s between songs -> 10 s now (at once after the keys); (2) light data by DMA (0.15.9). Every change of key and status lights is logged ("main: lights: ..."): a blink he sees without such a line = data or hardware.
- Dec 26 17:45-17:58, music gaps on 0.15.11: the whole box is off the network for up to 10 s (web page answer 10.5 s at 17:52:16, normally 88 ms; 14 of 208 answers over 0.5 s; Music Assistant "Slow send_bytes 9347 ms" to the box at 17:47:49). Signal -46..-53, no reconnect, no scan, processors 55-60 % idle.
  Suspect: packets waiting in socket queues hold the Wi-Fi driver's 64 receive buffers (no L2-to-L3 copy); 0.15.3 raised the UDP queues from 6 to 64. 0.15.12: copy to PSRAM, UDP queue 32. To be proven with the same one-a-second test.
- 0.15.13: one light at each key, the outer one (0 at "+", 23 at "-"); 1 and 22 stay dark. Nothing else changed.
- Way of working (Ivan, Dec 26): say what, why, what could go wrong and how to go back BEFORE building; one change per version; ask before tests on the box. Reserve for Sendspin stays 1.5 MB (~8 s).

## Dec 27 - music gaps
- 0.15.12 did not cure them: 10:16 (6.7 s), 12:08 (8.3 s, mid-song), 11:44 (2.6 s at a song change). Whole box off the network, not only Sendspin (web page 10.5 s on Dec 26 17:52). Reserve is 6-7 s in truth (104.5 ms blocks of 17-22 kB, 1.26 MB).
- Music Assistant is 2.11.2 since Dec 27 0:02: no more "Source stalled" at song ends.
- 0.15.14 = 0.15.13 + netwatch.c, a recorder and nothing else: time stamps for radio / network software / router / music, one line per stall, one summary every 10 minutes. 160 bytes of fast memory, no task, no flash.

## Install page: one pass (Dec 27)
- A board plugged in with BOOT held stayed in "waiting for download" after installing: a reset over the ESP32-S3's own
  USB keeps the start-up mode. docs/index.html now restarts it with the chip's watchdog (as esptool does), and
  "Wi-Fi setup only" wakes a board stuck like that. Watchdog restart proven on one real board (MAC ...66:f0);
  the whole new page only against a simulated board so far. Back: `git revert` of this commit. Firmware unchanged.
- 0.15.15 = 0.15.14 + the installer's task gets enough stack (12 kB, only once the installer talks; 6 kB overflowed when a
  room or Wi-Fi was saved: the board restarted and the page said "no answer", though everything was saved). The task logs
  what it never used. Streamer .20 stays on 0.15.14 for the gap recording. Back: put the 0.15.14 file and manifest back.
- 0.15.15 proven on a real board (Pool Bath): one pass, 5432 of 12288 bytes never used.

## Standing rule from Ivan (Dec 28)
Never touch anything of the music streaming in a new version without asking him first. Unrelated changes, memory use
above all, can affect it too: compare the memory sections with the previous version before every release and tell him.

## 0.15.16: update button on the box's page (Dec 28)
- Only components/zcore/www/index.html. "Firmware update" shows installed and newest version (manifest.json of the install
  page, fetched by the browser, only when that section is opened) and a button. Nothing installs by itself.
- Memory sections identical to 0.15.15 (page text +3264 bytes, same number of 64 kB pages).
- 0.15.15 against 0.15.14: the installer's task no longer starts at power-up, so 6 kB more fast memory is free.
- If the Bluetooth package changes in a release, the button does not send it: install it from the file for now.

## 0.15.17: presence sensor, coverage test and all adjustments (Dec 28)
- radar_core.c (the LD2410B's serial language, tests/radar_test.c), radar.c (task, /api/radar), page section "Presence sensor".
  Reach moving/still, sensitivity per distance with live bars, empty delay, 0.75/0.2 m steps, learn the empty room (sensor
  firmware 2.44 and up), the sensor's own Bluetooth, factory settings. All kept by the sensor: no flash writes in the box.
  Until the page's adjustments are opened the box only listens to the sensor, as before.
- Coverage test: high beep = somebody, low = empty, always like volume 50 %, ends after 30 min. Played like the wake chime.
- "Presence flash" and "Room empty after" on the page were never connected to anything: gone. Their fields in the settings
  structure stay, unused, so that saved settings keep their layout.
- Left out: the sensor's light threshold and output level (they only act on its output pin, which the box does not use), baud rate.
- Against 0.15.16: every object of sendspin, airplay, spotify, resampler and audio/spin/net is byte for byte the same code.
  Fast memory +32 bytes and two URL entries; same number of 64 kB PSRAM blocks. For that the page is now stored gzip-packed.
- Not yet run on a real box: measure the sensor's answers, beep loudness, music while the adjustments are open.
