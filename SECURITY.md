# Security Policy

## Attack surface

This library parses over-the-air Bluetooth Classic packets (baseband, FHS, LMP, L2CAP, SDP, AVDTP, AVRCP, RFCOMM,
HFP/HSP and SBC) from any Classic device in radio range during inquiry, paging, or while discoverable or connectable
(`components/softbr_a2dp/third_party/softbr/`, `components/softbr_a2dp/src/`).

## Reporting a vulnerability

Report security issues privately using GitHub's "Report a vulnerability" button on the Security tab of this repository
(https://github.com/pcider/softbr-a2dp/security/advisories/new). Do not open a public issue.

## Supported versions

Only the current release on `main` (`0.2.0`, targeting ESP-IDF v5.5.5) receives security fixes.

## Known weaknesses

- **Pairing (`btc_lmp.cpp`)**: unless the application asks for more, Secure Simple Pairing uses P-192 ECDH with
  `NoInputNoOutput` (Just Works, no man-in-the-middle check). On a board with a display
  `softbr_a2dp_set_pairing(SOFTBR_A2DP_PAIRING_DISPLAY, ...)` adds the check: the same six digits on both devices.
  It cannot help with a device that says it has no display, which an attacker's can say as well: the callback then gets
  `SOFTBR_A2DP_PAIRING_ASK`, or, when the board makes the connection, no question at all, and an application that wants
  only checked pairings says no to the first and does not connect to such devices. Peers without SSP fall back to legacy
  Bluetooth 2.0 PIN pairing (default `"0000"`, retrying `"1234"`); `SOFTBR_PIN` off refuses it. A peer that has SSP
  cannot ask for the PIN instead (up to 0.2.0 it could).
- **A device that says it lost the key (`btc_lmp.cpp`)**: when this board makes the connection and the other side has no
  link key or the wrong one, the board pairs again by itself, so that headphones that were reset still work. A device
  that fakes the address of known headphones can use this to take their place, get the audio (in a call, the
  microphone) and replace the stored bond. When the other side makes the connection, the same happens only while the
  board is discoverable; otherwise the link ends and the stored bond stays as it was.
- **Links opened by others (`btc_lmp.cpp`, `btc_l2cap_avdtp.cpp`)**: a device without a bond can pair only while the
  board is discoverable, and an unencrypted link gets the service records (SDP) and nothing else: no audio, no AVRCP, no
  RFCOMM, no voice. While discoverable, pairing asks nobody unless `softbr_a2dp_set_pairing` was called. The board has one link: a stranger that connects keeps it
  busy for about 45 s, after which a link that is still unencrypted is ended, and can connect again.
- **Link encryption (`btc_lmp.cpp`, `br_crypto.c`)**: Classic E0 stream cipher only (no Secure Connections / AES-CCM).
  Keys shorter than 7 bytes are refused (`BTC_LMP_ENC_KEY_MIN`) and the link is dropped, as the Core specification's
  answer to CVE-2019-9506 (KNOB) asks. E0 itself is an old cipher with known attacks; treat the audio as readable by a
  determined listener. When another device made the connection, this board does not challenge it itself: that device
  proves it has the key by sending something encrypted, so a recording of an earlier session, played back with the same
  address, clock and random numbers, can pass for it (it cannot read the answers). One in 65,536 packets sent at random
  passes the packet check too: a stranger that sends enough of them while encryption is starting can make the link count
  as encrypted. It then keeps the board's only link busy for longer than 45 s, but what it sends after that is still
  refused by the same check, so it opens no channel, gets no audio and does not change the stored bond.
- **Encryption that stops (`btc_lmp.cpp`, `btc_l2cap_avdtp.cpp`)**: the device that made the connection may stop
  encryption outside a call, as the specification lets it. The channels that are open then carry nothing until it is on
  again (audio, commands and volume changes wait for it), and after about 45 s without it the link is ended. Audio
  packets the radio already holds at that moment, up to eight, may still go out in clear.
- **Role switch (`btc_lmp.cpp`)**: off by default; when enabled (`-DSOFTBR_ROLE_SWITCH=1`), encryption pause and
  resume are not implemented, so E0 encryption is stopped during the switch and started again afterwards. What is said
  above about encryption that stops holds in between.
- **Stored bonds (`sbr_store.c`)**: link keys are stored in NVS (namespace `softbr_a2dp`); flash encryption is left to
  the application's ESP-IDF configuration.
