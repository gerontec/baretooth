# Changelog

Notable changes to `softbr-a2dp`. The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and the
project uses semantic versioning (`library.json`, `idf_component.yml`).

## [Unreleased]

### Added
- **Features can be left out to save flash**: options under "Soft-BR A2DP" > "Features", or `SOFTBR_WITH_...` macros
  with PlatformIO. What each one saves is in the [component's README](components/softbr_a2dp/README.md#features).
- **Memory sizes** standard, low or custom, with what each one trades.
- **Sound that waits can be kept encoded**, at a sixth of the memory (`BTC_MEDIA_AHEAD_MS`, off by default): the
  application may be away for longer between two writes with a smaller buffer. The low memory setting uses it: 7 KB less
  heap, and 100 ms instead of 75.
- **AAC files as they are** (`softbr_a2dp_use_aac`, `softbr_a2dp_write_aac`, `examples/a2dp_aac`), for headphones that
  take AAC; off by default.
- **A running connect or search can be ended** from another task: `softbr_a2dp_cancel`, `softbr_a2dp_sink_cancel`,
  `softbr_voice_cancel`.
- `softbr_a2dp_diag_text` shows how many frames the other side has confirmed.
- **Track information from a source**: title, artist, album, genre, length and position, repeat and shuffle, play status
  and battery, for car radios and speakers that show them, with the names of repeat, shuffle and the other modes for
  their menus (`softbr_a2dp_set_track`, `softbr_a2dp_set_play_status`,
  `softbr_a2dp_set_player_mode`, `softbr_a2dp_set_battery`). A source now also hears of the volume buttons on the
  headphones when they only offer it as a notification.
- **More from the source on a sink**: titles of up to 127 bytes (63 before), also from players that send them in parts,
  the genre, repeat and shuffle (`softbr_a2dp_sink_set_player_mode`), the source's battery and ours.
- Keys: fast forward and rewind, which are held, and mute.
- **Calls as phones have them**: a second call that waits, is held, swapped or joined (`softbr_voice_calls`), touch tones
  (`softbr_voice_tones`), the phone's voice recognition (`softbr_voice_assistant`), a ring tone from the gateway, the
  headset's battery at the phone and the phone's signal, battery and roaming at the headset. On by default,
  `SOFTBR_VOICE_CALL_OPTIONS` leaves it out.
- A hands-free unit can dial: `softbr_voice_dial_number`. It knows the numbers of all calls, also of those that ran before
  it connected, sees when the phone joins two of them, and can end or hold one of the two.
- The name of the phone's network (`network`, `SOFTBR_VOICE_EVT_NETWORK`), and for applications that cancel echo
  themselves a word to the other side to leave its own off (`echo_cancelling`, `SOFTBR_VOICE_EVT_ECHO`).
- **Music and calls on the same connection**, as headphones and phones have them: `softbr_voice_init` after
  `softbr_a2dp_sink_init` or `softbr_a2dp_init`. A call interrupts the music, which goes on by itself after it, and comes
  out of the sink's I2S output if it should. Before, a board was one of the three for a boot.
- **What the phone's assistant does**, for headsets with lights or a display, both ways: whether it listens, thinks or
  speaks, and what it heard and says as text (`assistant_status`, `SOFTBR_VOICE_EVT_ASSISTANT_STATE`, `_TEXT`). A helmet
  or a car can tell the phone that its safety mode is on (`softbr_voice_set_safety`).
- **A call on hold instead of answered** (response and hold), both ways: `softbr_voice_hold_ringing`, and `value` 5 of
  `SOFTBR_VOICE_EVT_CALL`. A headset with voice dialling of its own can ask the phone for the number that goes with a new
  voice tag (`softbr_voice_ask_tag_number`, and `voice_tags` as the phone).
- **Names and services while searching** (extended inquiry response), both ways: `softbr_a2dp_scan` knows most devices'
  names without connecting to each, `softbr_a2dp_device_t` says in `services` what a device can do, and phones that
  search see the board's name at once. On by default, `SOFTBR_EIR` leaves it out.
- **Pairing with a person's yes** (`softbr_a2dp_set_pairing`): a button on the board, a display on which the same six
  digits appear as on the phone, or keys to type what the phone shows (`softbr_a2dp_pairing_key`). For sources, sinks and
  calls; without a call to it a device pairs by itself, as before.
- **Pairing with a block of data** that the devices hand each other over NFC, a cable or another radio (Out of Band):
  `softbr_a2dp_oob_create` and `softbr_a2dp_oob_accept`. Each then knows that it pairs with the right one, without a display
  or a question. Off by default, `SOFTBR_OOB` (3.0 KB).
- **What a device has to prove** (`softbr_a2dp_set_security`): the application can insist on a pairing that was checked, or on
  Secure Connections, and devices that cannot do it are refused. `softbr_a2dp_bonds` says of each device what its pairing
  was worth. And without any setting: when the board connects to a device that was checked once and that says it has lost the key,
  only another checked pairing will do, so that somebody else with the same address gets no further.
- **Folders and tracks** (AVRCP browsing), both ways: a source shows its library to a car radio, which picks what plays
  (`softbr_a2dp_set_library`), and a sink with a display goes through the phone's (`softbr_a2dp_sink_browse_open`), looks
  for a name in it and puts tracks into the list that plays. The music goes first: browsing uses the gaps it leaves. Off by
  default, `SOFTBR_BROWSING` (18.4 KB).
- **Pictures of the tracks** (AVRCP cover art), both ways: a source gives the JPEG of the track that plays to a car radio
  (`softbr_a2dp_set_cover`), and a sink with a display gets the phone's (`softbr_a2dp_sink_set_cover_cb`). With browsing on
  as well, also those of the tracks in the lists (`picture` of the library, `softbr_a2dp_sink_browse_picture`). Off by
  default, `SOFTBR_COVER_ART` (12 KB).
- **Sniff mode**: while nothing plays the two devices meet every half a second or so instead of all the time, when a phone
  or headphones ask for it, or after `softbr_a2dp_set_sniff`. Left by itself for music and calls. On by default,
  `SOFTBR_SNIFF` leaves it out.
- **A new encryption key in time**: the cipher's clock comes round after 23.3 hours, and from then on it repeats what it
  has used. A link that stays up for 20 hours gets a new key, for which encryption pauses for a moment (LMP pause and
  resume): music goes on without a gap, a call loses up to 0.1 s of sound. The board also answers when a phone asks for
  it. With a device that cannot pause, a call that is still on after 22.5 hours ends with the link.
- **Secure Connections** (`SOFTBR_SECURE_CONNECTIONS`, off by default): pairing with the P-256 curve, both sides checked
  at once, and encryption with AES-CCM, with devices that have it too; `secure` in the status says so. Works in both roles
  on the ESP32-C6, ESP32-C3 and ESP32-S3. A board that only connects to others has them with every device. For one that
  others connect to (`SOFTBR_INCOMING`), the other device's address decides whether there is room for the longer
  packets. An ESP32-C6 does without them for about one device in sixteen; an ESP32-C3 or S3 has them only for about one
  in ten, and encrypts as before with the rest. It has run between our own boards only.

### Changed
- **ESP32-C3 and S3: about 24 KB more free memory.** The parts of Espressif's Bluetooth controller that only BLE needs run
  from flash (`SOFTBR_BLE_CODE_IN_FLASH`, on by default; with PlatformIO `tools/pio_ble_to_flash.py`), and the controller
  gets room for one BLE activity instead of six, and none for BLE 5 and mesh.
- **The SBC encoder takes a third of the time**: 47,000 instead of 129,000 cycles for a stereo frame on an ESP32-C3, 37,000
  instead of 97,000 on a C6, for the same bytes.
- **Better sound from an ESP32-C3 or S3 as the source**: 44.1 kHz music goes to an ESP32-C6 at bitpool 37 instead of 28 (240
  instead of 190 kbit/s). Packets are filled to the last byte (this part also from a C6), the next one goes out up to
  1.25 ms sooner after an answer, and the code for it is in RAM (`BR_HOT_IN_IRAM`, 5.1 KB, off with the low memory setting).
  A player with some 400 ms of coded sound in reserve can let it go on to bitpool 46 (290 kbit/s): `BTC_RATE_UP_PCT=88`.
- **The cipher takes half the time** on a chip that does other work next to the music, with 3.7 KB less of tables.
- **A stream reaches its bitpool sooner**: after the first six seconds it goes to what the link has room for at once, not a
  step at a time. After a single bad moment on the air as well: it stayed at the lowest quality for a minute or more after
  one that lasted a second.
- The packets that the radio part holds for the link are a memory setting (`BR_ACL_TX_CREDITS`); 8 instead of 12 in the low
  setting, 2.7 KB less.
- **What the radio receives waits in a ring of bytes instead of a queue of whole packets** (`BTC_RX_RING_BYTES` instead of
  `BTC_RX_QUEUE_DEPTH`): less memory for the same packets.
- The task that writes pairings to flash exists only while there is something to write.
- **Builds with `SOFTBR_SECURE_CONNECTIONS` derive a different Classic address** so that 3-slot packets with a MIC fit
  the modem's length byte. Switching `SOFTBR_SECURE_CONNECTIONS` on or off changes the board's Classic address, and
  devices paired before must pair again.
- **ESP32-C6 as the side that connects: it takes 3-slot packets now**, three times as much as before in that direction. An
  ESP32-C3 that a C6 connected to plays to it at bitpool 34 with nothing lost, where it was 10 with most of it lost.
- **`softbr_a2dp_write` with a timeout waits while no stream runs too**, and then takes nothing, so a loop that only writes
  is paced also while the music is stopped or a call is on. Before it filled the buffer and returned at once, which kept
  the CPU busy and threw the oldest part away at the next start. With `timeout_ms <= 0` nothing has changed.
- `softbr_a2dp_sink_track_t` has grown from 212 to 440 bytes: keep it off small stacks.
- **How long a silent link is kept** follows the specification: the side that connected says 5 s to the other one, which
  would otherwise hold a link that is gone for 20 s and take no new connection until then. The side that was connected to
  keeps to what it is told (it always gave up after 5 s before).

### Fixed
- **Music could stop for up to a second when the application asked for the status while it held a lock of its own**, for
  instance while it drew a page. The drawing then ran at the priority of the stream task until it was done, and the task
  that brings the sound did not run. In 0.2.0 as well. `softbr_a2dp_diag_text` now shows how much silence was sent.
- **ESP32-C3 and S3: an application that kept interrupts off for some 200 us could stop the board**
  (`BLE assert sch_prog.c 563`), most often while it called a device that did not answer. The radio is now put right when it
  stands still. In 0.2.0 as well.
- **A search could miss a device however long it lasted.** The 32 frequencies went out in groups of 8, in step with the
  1.28 s rhythm in which devices listen, so for some the right group was never there at the right time. In a model of
  devices that listen for 11.25 ms every 1.28 s, 72 % were never found; now it is 8 % within 10 s and 1 % within 15 s.
  In the simulator a board is found in 0.07 s to 0.3 s on average instead of 1 s. In 0.2.0 as well.
- A board that is searched for answers the first time it is asked, not after a random wait first.
- Asking for a call's audio while it was already up negotiated the codec again.
- **A gateway's audio could come up after its call had ended**, and stay up; the audio of a call that began while the
  last one's was being released never came. In 0.2.0 as well.
- **ESP32-C3 and S3 as the gateway: a call's audio could take over three seconds to end**, and the next call had none until
  then. In 0.2.0 as well.
- A gateway offered the codec twice for every request, and counted as connected before the headset had asked its last
  questions. A headset's set-up lost its order when the volume was set during it. When the link was lost during a call,
  the application was not told that the audio was gone. In 0.2.0 as well.
- A gateway or hands-free unit without wide band speech still had it in its service record. In 0.2.0 as well.
- **A device could ask for the old PIN pairing (`0000`) although both sides have Secure Simple Pairing**, or in the
  middle of one, and so get past its keys. In 0.2.0 as well.
- A pairing's keys and random numbers stayed in memory after it had ended. In 0.2.0 as well.
- A pairing that the other device calls off half way ends at once, where the board waited for up to 45 s; messages of a
  pairing that come twice or out of order are refused.
- **ESP32-C6: the answer to a 3-slot packet of less than about 120 bytes was never heard**, so the packet was sent
  again and again until the link went back to 1-slot packets. In 0.2.0 as well.
- **ESP32-C3 and S3: a crash ("Cache error") when a device that connected to the board was answered while a pairing was
  being saved.** In 0.2.0 as well. CI now checks every image for flash accesses from interrupts (`tools/check_iram.py`).
- **ESP32-C3 and S3 as the peripheral: it could miss the acknowledgement of its own packet for ever** when a C6 that
  sends every second slot was the central: no channel opened, or the sound stopped. In 0.2.0 as well.
- **ESP32-C3 and S3: a crash when a device that connected to the board takes 3-slot packets**, with the first long packet
  the board sent it, so with music to most devices that connect by themselves. In 0.2.0 as well.
- **ESP32-C3 and S3 as the peripheral: with a central that takes its time between packets nothing was ever acknowledged**
  and no stream started. The board now learns in which slot that central answers, and can listen in it at shorter
  notice: music from an ESP32-C6 stays at bitpool 28 and more.
- **After a role switch (off by default) the music fell to the lowest bitrate for half a minute**, with gaps. It now goes on
  as before.
- **Music to a device that had connected to the board itself had a lower bitrate than the link carries**: the wait for the
  other side's next packet was taken for load. An ESP32-C6 now keeps bitpool 28 there, where it went down to 17. In 0.2.0
  as well.
- **After a call the connection could stop working**: a headset of ours that let go of the call's audio first was at times
  not heard any more by an ESP32-C3 or S3 gateway, whose side of the audio stayed up.
- **ESP32-C3 and S3: a crash (`BLE assert sch_prog.c 563`) when a connect, search or name request began while the board was
  discoverable or connectable, or right after a call that nobody had answered.** What still waited in the controller's
  queue ran after the cancel and stalled it. The port now waits for the queue to empty first. In 0.2.0 as well.
- **A connect failed for good when the first packets of a new link were lost**, after the device had already answered the
  call. The board now goes on calling until the page timeout, as the standard has it. In 0.2.0 as well.
- **A board that was connected to could lose packets, or send some that the other side dropped as repeated**, when a report
  of its radio came late or a call's audio was set up just then. It had confirmed the packet already, but then forgot it.
  Music hardly shows it; calls lost messages for good, up to a call's audio that did not end and commands that no longer
  came through. In 0.2.0 as well.
- **A call could end after five seconds** with voice up on one side only, when the central was idle at the wrong moment.
  In 0.2.0 as well.
- **A sink lost the play status or the track of a phone that refuses one of its requests**, for example the battery, or
  whose user takes another music app: the reason of the refusal was read as the number of the event. In 0.2.0 as well.
- **A short gap in the music at a high bitrate after a longer message from the headphones**, at a change of the track for
  example: for 0.1 s after it the board that had connected listened for long answers, which cost the music its time. In
  0.2.0 as well.
- **The end of a link is always told by the library's own task.** `softbr_a2dp_disconnect` and
  `softbr_a2dp_sink_disconnect` called the application's callbacks from the task that called them, when the other side's
  word came late: a callback that took a lock which that task held waited for ever. In 0.2.0 as well.
- **Button presses, volume and track changes could be lost while music played**, as they competed with it for the same
  transmit slots. In 0.2.0 as well.
- The bitrate answers a link that falls behind at once, from the packets that wait and the measured rate, and comes down
  when a short queue keeps losing packets.
- **A gap about 1.5 s after the music started** on a link slower than the bitrate it starts with, and again after every
  pause: the first seconds are now watched more closely, and after a pause the music goes on with the bitrate it had
  found.
- **The encryption of a link that stayed up for more than 23 hours repeated itself**, see the new key above. In 0.2.0 as
  well.
- With the role switch (off by default), music that waited could be sent without encryption for the moment the switch
  needs it off. In 0.2.0 as well.
- A block of music that was being written while `softbr_a2dp_stop` was called was heard alone at the next start.
- **`softbr_a2dp_stop` followed at once by `softbr_a2dp_start` left the stream suspended**, although start had returned
  `ESP_OK`. In 0.2.0 as well.
- `softbr_a2dp_start` in one of the library's callbacks waited for itself for 3 s; it now returns `ESP_ERR_INVALID_STATE`.
- `softbr_voice_init` can be called again after it failed.
- The audio of a call was not released when that was asked for before the calls' connection was up again. In 0.2.0 as well.
- **Messages about encryption that come at the wrong time are refused.** Between a stop and a start they come in clear, so
  they could be anyone's: another key size, a second start, a stop nobody asked for. None of them sent anything in clear
  that was not already so, but they could leave a link that carried nothing any more, or one with a shorter key than
  agreed on. In 0.2.0 as well, without the pause.
- **A device that connected and left again while the board was calling another one** left its key behind: the board used it
  for the one it had called, and paired anew. In 0.2.0 as well.
- A device that answers an authentication with "not now" is asked again a little later; before, the board threw the key away
  and paired anew. In 0.2.0 as well.
- A request to swap the roles is refused while the two pair or authenticate, whose messages go by the roles, and the board as
  the peripheral takes no encryption before an authentication. In 0.2.0 as well.

## [0.2.0] - 2026-12-23

First public release. What runs on which chip, and what has only been simulated, is listed feature by feature in
[docs/spec-coverage.md](docs/spec-coverage.md). Licence: AGPL-3.0-or-later, with an additional permission for
Espressif's binary libraries ([ADDITIONAL-PERMISSION.md](ADDITIONAL-PERMISSION.md)).

### Added
- **Link layer**: Bluetooth Classic Basic Rate in software on the BLE radio of the ESP32-C3, ESP32-S3 and ESP32-C6, as
  central and as peripheral: inquiry, paging, 1-slot and 3-slot packets, ARQ, E0 encryption, adaptive hopping, SCO and
  eSCO slots, and a role switch that is off by default (`-DSOFTBR_ROLE_SWITCH=1`).
- **A2DP source** (`softbr_a2dp.h`, `examples/a2dp_tone`, `examples/a2dp_wav`): any PCM rate in, fixed-point SBC with an
  adaptive bitpool, AVRCP keys and absolute volume, bonds kept in NVS.
- **A2DP sink** (`softbr_a2dp_sink.h`, `examples/a2dp_sink`): SBC decoder, jitter buffer with drift correction, output
  over I2S, USB or a callback, delay reporting, optional SCMS-T, track metadata and absolute volume.
- **Voice** (`softbr_voice.h`, `examples/voice_bench`): HFP 1.8 and HSP 1.2 as gateway and as hands-free or headset,
  CVSD and mSBC with packet-loss concealment.
- **Builds**: ESP-IDF component, and a PlatformIO library for the C3 and S3 (`examples/platformio`).
- **Tests**: host suites with ASan and UBSan, two engines talking over simulated air (`sim_duplex`), libFuzzer targets for
  everything that reads a peer's packets, and a Basic Rate decoder for SDR captures (`tools/br_sniff.py`).

### Security
- Encryption keys shorter than 7 bytes are refused (CVE-2019-9506), and encryption never starts without a link key.
- A device without a bond can pair only while the board is discoverable, and an unencrypted link gets SDP only and is
  ended after about 45 s.
- An independent review before the release found these issues, all fixed and covered by tests. A link another device
  opens counts as encrypted only when that device has sent something encrypted, not when it has asked for encryption,
  and a clear LMP_accepted no longer starts ours (either let a device that only copied the address of a paired one in).
  Open channels carry nothing while encryption is off. A refusal of a pairing request or a name that was not asked for
  changes nothing. A role switch no longer lets a device pair that could not before. A mono or dual-channel SBC
  configuration with a bitpool above 128 no longer hangs the encoder. An L2CAP length near 65535, an SDP answer that
  never ends and a media channel opened too early are refused.
- A second review of those fixes found these issues, fixed too. A clear packet in the slot that was ready when encryption
  was turned on counted as encrypted. A device could pair during a scan that only asks for names. During a role switch
  what came in clear was still taken for up to 3 s. Two tasks could work on the same link's state when a callback took
  more than 2 s, and a stream that ended at the wrong moment could crash a two-core chip. A device that connected in the
  moment the application ended a link or opened one lost its link, or was answered with another device's key.

### Known issues
- One link at a time, and one of source, sink or voice per boot. A2DP is SBC only (voice uses CVSD and mSBC), no EDR,
  no LE Audio, no BLE alongside. Not Bluetooth-qualified. Tied to ESP-IDF v5.5.5.
- This version has run between an ESP32-C3 and an ESP32-C6 only, not yet with a phone, a computer or a commercial
  headset (earlier versions played to commercial headphones). On the ESP32-S3 it is built but has not run.
- ESP32-C3 as a peripheral (the ESP32-S3 shares its port): an early link or the first packets are still lost now and
  then; as a source to a central that takes 1-slot packets only it reaches about 86 kbit/s, too little for audio; it
  sends no voice packets.
- ESP32-C6: about 4.6 % of central addresses hold it to 1-slot packets as a peripheral, and as a central it receives
  1-slot packets only.
- Role switch: a switch that made an ESP32-C3 the peripheral stalled its radio.
