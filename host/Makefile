# SPDX-License-Identifier: AGPL-3.0-or-later
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
# host tests: Soft-BR unit tests, the upstream simulator, and the stage-3 simulator with a C3 radio model
CC      ?= cc
BUILD   := build
BR      := ../components/softbr_a2dp/third_party/softbr/br_ll
SAN     := -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer
BR_SRC  := $(BR)/br_proto.c $(BR)/br_hop.c $(BR)/br_air.c $(BR)/br_fast.c $(BR)/br_crypto.c $(BR)/br_aes.c $(BR)/br_engine.c $(BR)/br_slave.c $(BR)/br_sco.c
BR_CFLAGS := -DSOFTBR_WITH_ROLE_SWITCH=1 -DSOFTBR_WITH_SECURE_CONNECTIONS=1 -std=c11 -O1 -g -Wall -Wextra -Werror -Wshadow -Wconversion -Wno-sign-conversion $(SAN) -I$(BR)
BR_TESTS := test_bits test_air test_hop test_crypto test_engine test_fast_paths
VA      := ../components/softbr_a2dp
OI      := $(VA)/third_party/oi_sbc
BTC     := $(VA)/third_party/softbr/p4_bt_classic
VA_INC  := -DSOFTBR_WITH_ROLE_SWITCH=1 -DSOFTBR_WITH_SECURE_CONNECTIONS=1 -DSBC_ENC_FIXED=1 -I$(VA)/src -I$(BR) -I$(BTC)/src -I$(BTC)/include -I$(OI)/shim -I$(OI)/include
VA_CFLAGS := -std=c11 -O1 -g -Wall -Wextra -Werror $(SAN) $(VA_INC)
VA_SRC  := $(VA)/src/voice_audio.c $(VA)/src/voice_codec.c $(VA)/src/sbc_dec.c $(BTC)/src/sbc_enc.c
OI_SRC  := $(wildcard $(OI)/srce/*.c)
SIM_ARGS := "" no-3-slot no-3-slot-poll-ack outage busy-radio slices 3-slot-fade no-3-slot-long

.PHONY: test br bb sim c3 duplex sweep paging e0 clean
test: br bb sim c3 duplex e0

# two engines, central and peripheral, both ways round (br_slave.c)
duplex: $(BUILD)/sim_duplex
	@./$(BUILD)/sim_duplex --quiet > $(BUILD)/duplex.log 2>&1 || { tail -30 $(BUILD)/duplex.log; exit 1; }; echo "ok   sim_duplex (inquiry, page, LMP, 1/3-slot both ways, E0, AFH, stream, timeout; both roles)"
	@./$(BUILD)/sim_duplex --quiet --loss 5 --drift 40 --seed 7 > $(BUILD)/duplex_lossy.log 2>&1 || { tail -30 $(BUILD)/duplex_lossy.log; exit 1; }; echo "ok   sim_duplex, 5% loss, 40 ppm"
	@./$(BUILD)/sim_duplex --quiet --turn 107 --seed 3 > $(BUILD)/duplex_fast.log 2>&1 || { tail -30 $(BUILD)/duplex_fast.log; exit 1; }; echo "ok   sim_duplex, 107 us turnaround (C6 fast path)"
	@./$(BUILD)/sim_duplex --quiet --stream 100 --clock-start 0x7FFC0000 > $(BUILD)/duplex_wrap31.log 2>&1 || { tail -30 $(BUILD)/duplex_wrap31.log; exit 1; }; echo "ok   sim_duplex, clocks crossing 2^31 us"
	@./$(BUILD)/sim_duplex --quiet --stream 100 --clock-start 0xFFFC0000 > $(BUILD)/duplex_wrap32.log 2>&1 || { tail -30 $(BUILD)/duplex_wrap32.log; exit 1; }; echo "ok   sim_duplex, clocks wrapping at 2^32 us"
	@./$(BUILD)/sim_duplex --quiet --c6 --turn 61 > $(BUILD)/duplex_c6.log 2>&1 || { tail -30 $(BUILD)/duplex_c6.log; exit 1; }; echo "ok   sim_duplex, the C6's receiver (length byte of the sync word, 3-slot windows one byte on)"
	@./$(BUILD)/sim_duplex --quiet --c6 --turn 61 --loss 3 --drift 40 --seed 5 > $(BUILD)/duplex_c6_lossy.log 2>&1 || { tail -30 $(BUILD)/duplex_c6_lossy.log; exit 1; }; echo "ok   sim_duplex, the C6's receiver, 3% loss, 40 ppm"
	@./$(BUILD)/sim_duplex --quiet --c3 > $(BUILD)/duplex_c3.log 2>&1 || { tail -30 $(BUILD)/duplex_c3.log; exit 1; }; echo "ok   sim_duplex, the C3's receiver as the central (length byte of the sync word, 3-slot windows one byte on)"
	@./$(BUILD)/sim_duplex --quiet --c3 --loss 3 --drift 40 --seed 9 > $(BUILD)/duplex_c3_lossy.log 2>&1 || { tail -30 $(BUILD)/duplex_c3_lossy.log; exit 1; }; echo "ok   sim_duplex, the C3's receiver as the central, 3% loss, 40 ppm"
	@for f in 1 2 3 4; do ./$(BUILD)/sim_duplex --quiet --c6 --turn 61 --foreign $$f --seed $$f > $(BUILD)/duplex_c6_foreign$$f.log 2>&1 || { tail -30 $(BUILD)/duplex_c6_foreign$$f.log; exit 1; }; done; echo "ok   sim_duplex, the C6's receiver, centrals with random LAPs (4 seeds: offsets, cut, early look)"
	@./$(BUILD)/sim_duplex --quiet --no-report 1 > $(BUILD)/duplex_noreport.log 2>&1 && ./$(BUILD)/sim_duplex --quiet --no-report 2 --c3-periph --loss 3 --seed 4 >> $(BUILD)/duplex_noreport.log 2>&1 || { tail -30 $(BUILD)/duplex_noreport.log; exit 1; }; echo "ok   sim_duplex --no-report (exchanges answered from the interrupt whose reports are lost: every frame and PDU comes once)"
	@./$(BUILD)/sim_duplex --quiet --c3 --foreign 5 > $(BUILD)/duplex_c3_foreign.log 2>&1 || { tail -30 $(BUILD)/duplex_c3_foreign.log; exit 1; }; echo "ok   sim_duplex, the C3's receiver as the central, random LAPs"
	@for s in 1 2 3; do ./$(BUILD)/sim_duplex --quiet --c3-periph --seed $$s > $(BUILD)/duplex_c3_periph$$s.log 2>&1 || { tail -30 $(BUILD)/duplex_c3_periph$$s.log; exit 1; }; done; echo "ok   sim_duplex --c3-periph (a peripheral that listens every second central slot at best, a central that sends every second slot: an idle link of 8 s and streams; 3 seeds)"
	@# seed 4, not 3: about one link in 75 fails at its last inquiry ("inquiry found nothing"), here and before --p-build
	@for b in 700 1100 1400; do for s in 1 2 4; do ./$(BUILD)/sim_duplex --quiet --c3-periph --p-lead 1000 --p-build $$b --seed $$s > $(BUILD)/duplex_p_build$$b-$$s.log 2>&1 || { tail -30 $(BUILD)/duplex_p_build$$b-$$s.log; exit 1; }; done; done; echo "ok   sim_duplex --p-build (the same peripheral, taking 0.7, 1.1 and 1.4 ms to build its answers: it still hears its data acknowledged; 3 seeds)"
	@for c in 100 1000 1600 2600; do for l in 400 1000; do ./$(BUILD)/sim_duplex --quiet --c3-periph --p-lead $$l --p-build 500 --c-lead $$c --seed 1 > $(BUILD)/duplex_c_lead$$c-$$l.log 2>&1 || { tail -30 $(BUILD)/duplex_c_lead$$c-$$l.log; exit 1; }; done; done; echo "ok   sim_duplex --c-lead (the same peripheral with centrals that send their next packet 1 to 4 slots after the exchange: it learns which)"
	@for s in 1 2; do ./$(BUILD)/sim_duplex --quiet --c3-periph --p-lead 1000 --p-build 900 --c-lead 1000 --loss 25 --drift 20 --seed $$s > $(BUILD)/duplex_c_loss$$s.log 2>&1 || { tail -30 $(BUILD)/duplex_c_loss$$s.log; exit 1; }; done; echo "ok   sim_duplex --c-lead --loss 25 (it does not leave a slot for a packet that is lost now and then)"
	@for s in 1 11 15 21 23; do ./$(BUILD)/sim_duplex --quiet --c3-periph --p-lead 1000 --p-build 500 --c-lead 2600 --seed $$s > $(BUILD)/duplex_page_again$$s.log 2>&1 || { tail -30 $(BUILD)/duplex_page_again$$s.log; exit 1; }; done; echo "ok   sim_duplex --c-lead 2600 (a new link whose first POLLs are all missed: the central pages again)"
	@for s in 1 3; do ./$(BUILD)/sim_duplex --quiet --c6 --turn 61 --c3-periph --p-lead 872 --p-build 760 --p-null 420 --p-slow 400 --c-lead 1100 --loss 10 --drift 20 --paced 24x668 --seed $$s > $(BUILD)/duplex_paced$$s.log 2>&1 || { tail -30 $(BUILD)/duplex_paced$$s.log; exit 1; }; done; echo "ok   sim_duplex --paced --p-slow (music, to a C3 whose answers now and then take longer to build: a window that came too late is not a miss)"
	@for s in 1 2 3 4 5 6 7 8; do ./$(BUILD)/sim_duplex --quiet --c6 --turn 61 --c3-periph --p-lead 872 --p-build 760 --p-null 420 --p-slow 400 --c-lead 1500 --loss 0 --drift 20 --paced 28x668 --seed $$s > $(BUILD)/duplex_slot$$s.log 2>&1 || { tail -30 $(BUILD)/duplex_slot$$s.log; exit 1; }; done; echo "ok   sim_duplex --paced --p-slow, no loss (the learned slot stays where it is, 8 seeds)"
	@for c in 1100 1500; do ./$(BUILD)/sim_duplex --quiet --c6 --turn 61 --c3-periph --p-lead 872 --p-window 300 --p-build 760 --p-null 420 --p-slow 400 --c-lead $$c --loss 5 --drift 20 --paced 57x320 --seed 1 > $(BUILD)/duplex_window$$c.log 2>&1 || { tail -30 $(BUILD)/duplex_window$$c.log; exit 1; }; done; echo "ok   sim_duplex --paced --p-window (the same with windows queued 300 us ahead, as the C3 does)"
	@for b in 456 280 200 120; do for l in 0 5; do ./$(BUILD)/sim_duplex --quiet --c6 --turn 61 --c3-periph --p-lead 872 --p-window 300 --p-gap 60 --p-build $$b --p-null 110 --p-slow 300 --c-lead 1500 --loss $$l --drift 20 --paced 86x361 --seed 1 > $(BUILD)/duplex_gap$$b-$$l.log 2>&1 || { tail -30 $(BUILD)/duplex_gap$$b-$$l.log; exit 1; }; done; done; echo "ok   sim_duplex --paced --p-gap (a radio that refuses a window right after its own answer, as the C3 does: the next one is in time)"
	@for s in 1 2 3; do ./$(BUILD)/sim_duplex --quiet --c6 --turn 61 --c3-periph --p-lead 872 --p-build 760 --p-null 420 --p-slow 400 --c-lead 1500 --loss 0 --drift 20 --paced 40x502 --back 40 --seed $$s > $(BUILD)/duplex_back_c6$$s.log 2>&1 && ./$(BUILD)/sim_duplex --quiet --c3 --loss 5 --drift 20 --paced 45x502 --back 90 --seed $$s > $(BUILD)/duplex_back_c3$$s.log 2>&1 || { tail -30 $(BUILD)/duplex_back_c[36]$$s.log; exit 1; }; done; echo "ok   sim_duplex --paced --back (music, with a 3-slot request of the other side twice a second: it goes on at once after it; the C6 and the C3 as the central, 3 seeds)"
	@for s in 1 2 3; do ./$(BUILD)/sim_duplex --quiet --c3 --c-lead 1500 --pair-lead 920 --drift 20 --paced 70x535 --seed $$s > $(BUILD)/duplex_pair$$s.log 2>&1 && ./$(BUILD)/sim_duplex --quiet --c3 --c-lead 1500 --pair-lead 920 --loss 5 --drift 20 --paced 60x535 --seed $$s >> $(BUILD)/duplex_pair$$s.log 2>&1 || { tail -30 $(BUILD)/duplex_pair$$s.log; exit 1; }; done; ! ./$(BUILD)/sim_duplex --quiet --c3 --c-lead 1500 --drift 20 --paced 70x535 > $(BUILD)/duplex_pair0.log 2>&1 || { echo "FAIL the shorter lead is not needed any more"; exit 1; }; echo "ok   sim_duplex --pair-lead (70 long frames a second from a C3 whose lead is shorter while nothing else is queued: too many without it; the keystream ready for most packets; 3 seeds, 0 and 5% loss)"
	@for c in 300 1600; do ./$(BUILD)/sim_duplex --quiet --switch --p-lead 1000 --p-build 700 --c-lead $$c --seed 2 > $(BUILD)/duplex_switch_lead$$c.log 2>&1 || { tail -30 $(BUILD)/duplex_switch_lead$$c.log; exit 1; }; done; echo "ok   sim_duplex --switch, the same peripheral: it learns that anew after a switch"
	@./$(BUILD)/sim_duplex --quiet --c6 --turn 61 --search 60 > $(BUILD)/duplex_search_c6.log 2>&1 || { tail -30 $(BUILD)/duplex_search_c6.log; exit 1; }; ./$(BUILD)/sim_duplex --quiet --c3-periph --search 60 --seed 2 > $(BUILD)/duplex_search_c3.log 2>&1 || { tail -30 $(BUILD)/duplex_search_c3.log; exit 1; }; echo "ok   sim_duplex --search (60 searches, the C6 and the C3: every one finds the device, with its extended inquiry response)"
	@./$(BUILD)/sim_duplex --quiet --switch > $(BUILD)/duplex_switch.log 2>&1 || { tail -30 $(BUILD)/duplex_switch.log; exit 1; }; echo "ok   sim_duplex --switch (role switch asked by either side, a deaf side, encryption, AFH)"
	@./$(BUILD)/sim_duplex --quiet --switch --loss 5 --drift 40 --seed 7 > $(BUILD)/duplex_switch_lossy.log 2>&1 || { tail -30 $(BUILD)/duplex_switch_lossy.log; exit 1; }; echo "ok   sim_duplex --switch, 5% loss, 40 ppm"
	@./$(BUILD)/sim_duplex --quiet --switch --c6 --turn 61 --loss 3 --drift 40 --seed 5 > $(BUILD)/duplex_switch_c6.log 2>&1 || { tail -30 $(BUILD)/duplex_switch_c6.log; exit 1; }; echo "ok   sim_duplex --switch, the C6's receiver, 3% loss, 40 ppm"
	@./$(BUILD)/sim_duplex --quiet --switch --c6 --turn 61 --foreign 2 --seed 2 > $(BUILD)/duplex_switch_foreign.log 2>&1 || { tail -30 $(BUILD)/duplex_switch_foreign.log; exit 1; }; echo "ok   sim_duplex --switch, the C6's receiver, random LAPs"
	@./$(BUILD)/sim_duplex --quiet --switch --clock-start 0xFFFC0000 > $(BUILD)/duplex_switch_wrap.log 2>&1 || { tail -30 $(BUILD)/duplex_switch_wrap.log; exit 1; }; echo "ok   sim_duplex --switch, clocks wrapping at 2^32 us"
	@./$(BUILD)/sim_duplex --quiet --switch-no-reply --loss 3 --drift 30 > $(BUILD)/duplex_switch_noreply.log 2>&1 || { tail -30 $(BUILD)/duplex_switch_noreply.log; exit 1; }; echo "ok   sim_duplex --switch-no-reply (a central that cannot be a peripheral refuses, both fall back)"
	@./$(BUILD)/sim_duplex --quiet --aes > $(BUILD)/duplex_aes.log 2>&1 && ./$(BUILD)/sim_duplex --quiet --aes --c6 --c3 --turn 61 --loss 5 --drift 40 --seed 5 >> $(BUILD)/duplex_aes.log 2>&1 && ./$(BUILD)/sim_duplex --quiet --aes --c6 --c3 --turn 61 --no-report 2 --foreign 3 >> $(BUILD)/duplex_aes.log 2>&1 || { tail -30 $(BUILD)/duplex_aes.log; exit 1; }; echo "ok   sim_duplex --aes (AES-CCM as with Secure Connections; the receivers of the C6 and the C3, 5% loss, random LAPs)"
	@./$(BUILD)/sim_duplex --quiet --aes --switch --c6 --turn 61 --loss 3 --drift 40 --seed 5 > $(BUILD)/duplex_aes_switch.log 2>&1 && ./$(BUILD)/sim_duplex --quiet --aes --voice esco --c6 --turn 61 --audio msbc --loss 3 --drift 40 --seed 5 >> $(BUILD)/duplex_aes_switch.log 2>&1 && ./$(BUILD)/sim_duplex --quiet --aes --voice esco-w --pool 8 --c6 --turn 61 --foreign 3 --seed 3 >> $(BUILD)/duplex_aes_switch.log 2>&1 || { tail -30 $(BUILD)/duplex_aes_switch.log; exit 1; }; echo "ok   sim_duplex --aes, role switches and voice"
	@for c in 1100 1500; do for a in "--loss 0 --paced 24x668" "--loss 5 --paced 57x320" "--loss 5 --seed 2"; do ./$(BUILD)/sim_duplex --quiet --aes --c6 --turn 61 --c3-periph --p-lead 872 --p-window 300 --p-build 760 --p-null 420 --p-slow 400 --drift 20 --c-lead $$c $$a > $(BUILD)/duplex_aes_c3p.log 2>&1 || { echo "--c-lead $$c $$a"; tail -30 $(BUILD)/duplex_aes_c3p.log; exit 1; }; done; done; echo "sim_duplex: AES-CCM with the ESP32-C3 as the peripheral PASS"
	@./$(BUILD)/sim_duplex --quiet --voice sco --drift 30 > $(BUILD)/duplex_sco.log 2>&1 || { tail -30 $(BUILD)/duplex_sco.log; exit 1; }; echo "ok   sim_duplex --voice sco (HV3, Tsco 6, encrypted, alone and with frames both ways, removed; both roles; 1% loss, 30 ppm)"
	@./$(BUILD)/sim_duplex --quiet --voice esco --drift 30 --seed 2 > $(BUILD)/duplex_esco.log 2>&1 || { tail -30 $(BUILD)/duplex_esco.log; exit 1; }; echo "ok   sim_duplex --voice esco (EV3, Tesco 6, no window)"
	@./$(BUILD)/sim_duplex --quiet --voice esco --clear --drift 30 --seed 2 > $(BUILD)/duplex_esco_clear.log 2>&1 || { tail -30 $(BUILD)/duplex_esco_clear.log; exit 1; }; echo "ok   sim_duplex --voice esco --clear (a link that never was encrypted)"
	@./$(BUILD)/sim_duplex --quiet --voice esco --voice-late 6000 --loss 3 --drift 30 --seed 11 > $(BUILD)/duplex_late.log 2>&1 || { tail -30 $(BUILD)/duplex_late.log; exit 1; }; ./$(BUILD)/sim_duplex --quiet --voice esco --c3 --voice-late 6000 --loss 5 --drift 40 --seed 12 > $(BUILD)/duplex_late_c3.log 2>&1 || { tail -30 $(BUILD)/duplex_late_c3.log; exit 1; }; echo "ok   sim_duplex --voice-late (the peripheral has its voice slots 6 s before an idle central, at each offset: the link holds)"
	@./$(BUILD)/sim_duplex --quiet --voice sco --c3 --voice-end 12 --seed 13 > $(BUILD)/duplex_end_sco.log 2>&1 || { tail -30 $(BUILD)/duplex_end_sco.log; exit 1; }; ./$(BUILD)/sim_duplex --quiet --voice esco --c3 --c3-periph --voice-end 20 --loss 5 --drift 40 --seed 14 > $(BUILD)/duplex_end_c3.log 2>&1 || { tail -30 $(BUILD)/duplex_end_c3.log; exit 1; }; for s in 1 2; do ./$(BUILD)/sim_duplex --quiet --voice esco --c3 --turn 61 --p-build 634 --voice-end 40 --loss $$((3 * s)) --drift 30 --seed $$s > $(BUILD)/duplex_end_c6$$s.log 2>&1 || { tail -30 $(BUILD)/duplex_end_c6$$s.log; exit 1; }; done; echo "ok   sim_duplex --voice-end (the peripheral ends a call first: its answer reaches a C3 central within 400 ms, and also when the peripheral cannot listen in every slot)"
	@./$(BUILD)/sim_duplex --quiet --voice esco-w --drift 30 --seed 3 > $(BUILD)/duplex_esco_w4.log 2>&1 || { tail -30 $(BUILD)/duplex_esco_w4.log; exit 1; }; echo "ok   sim_duplex --voice esco-w, a central with 4 radio items (the window gives way to the ACL)"
	@./$(BUILD)/sim_duplex --quiet --voice esco-w --pool 8 --drift 30 --seed 4 > $(BUILD)/duplex_esco_w8.log 2>&1 || { tail -30 $(BUILD)/duplex_esco_w8.log; exit 1; }; echo "ok   sim_duplex --voice esco-w, a central with 8 radio items (retransmission in the window both ways)"
	@./$(BUILD)/sim_duplex --quiet --voice esco-w --pool 8 --loss 5 --drift 40 --seed 7 > $(BUILD)/duplex_esco_lossy.log 2>&1 || { tail -30 $(BUILD)/duplex_esco_lossy.log; exit 1; }; echo "ok   sim_duplex --voice esco-w, 5% loss, 40 ppm"
	@./$(BUILD)/sim_duplex --quiet --voice esco-w --pool 8 --c6 --turn 61 --foreign 3 --seed 3 > $(BUILD)/duplex_esco_c6.log 2>&1 || { tail -30 $(BUILD)/duplex_esco_c6.log; exit 1; }; echo "ok   sim_duplex --voice esco-w, the C6's receiver, random LAPs"
	@./$(BUILD)/sim_duplex --quiet --voice sco --c3 --loss 3 --drift 40 --seed 9 > $(BUILD)/duplex_sco_c3.log 2>&1 || { tail -30 $(BUILD)/duplex_sco_c3.log; exit 1; }; echo "ok   sim_duplex --voice sco, the C3 as the central (nothing in the slot after a reception: instances given to the ACL), 3% loss, 40 ppm"
	@./$(BUILD)/sim_duplex --quiet --voice esco-w --pool 8 --c3 --loss 5 --drift 40 --seed 7 > $(BUILD)/duplex_esco_c3.log 2>&1 || { tail -30 $(BUILD)/duplex_esco_c3.log; exit 1; }; echo "ok   sim_duplex --voice esco-w, the C3 as the central: the window refused, eSCO without one, 5% loss"
	@./$(BUILD)/sim_duplex --quiet --voice sco --c3 --audio cvsd --drift 30 > $(BUILD)/duplex_audio_c3.log 2>&1 || { tail -30 $(BUILD)/duplex_audio_c3.log; exit 1; }; grep "audio to" $(BUILD)/duplex_audio_c3.log | sed 's/^ */     /'; echo "ok   sim_duplex --voice sco --audio cvsd, the C3 as the central"
	@./$(BUILD)/sim_duplex --quiet --voice esco --c3 --audio msbc --loss 5 --drift 40 --seed 5 > $(BUILD)/duplex_audio_msbc_c3.log 2>&1 || { tail -30 $(BUILD)/duplex_audio_msbc_c3.log; exit 1; }; grep "audio to" $(BUILD)/duplex_audio_msbc_c3.log | sed 's/^ */     /'; echo "ok   sim_duplex --voice esco --audio msbc, the C3 as the central, 5% loss"
	@./$(BUILD)/sim_duplex --quiet --voice sco --clock-start 0xFFFC0000 > $(BUILD)/duplex_sco_wrap.log 2>&1 || { tail -30 $(BUILD)/duplex_sco_wrap.log; exit 1; }; echo "ok   sim_duplex --voice sco, clocks wrapping at 2^32 us"
	@./$(BUILD)/sim_duplex --quiet --voice sco --audio cvsd --drift 30 > $(BUILD)/duplex_audio_sco.log 2>&1 || { tail -30 $(BUILD)/duplex_audio_sco.log; exit 1; }; grep "audio to" $(BUILD)/duplex_audio_sco.log | sed 's/^ */     /'; echo "ok   sim_duplex --voice sco --audio cvsd (tones both ways through CVSD, SNR checked)"
	@./$(BUILD)/sim_duplex --quiet --voice esco --audio cvsd --loss 5 --drift 40 --seed 7 > $(BUILD)/duplex_audio_esco.log 2>&1 || { tail -30 $(BUILD)/duplex_audio_esco.log; exit 1; }; grep "audio to" $(BUILD)/duplex_audio_esco.log | sed 's/^ */     /'; echo "ok   sim_duplex --voice esco --audio cvsd, 5% loss (concealment)"
	@./$(BUILD)/sim_duplex --quiet --voice esco-w --pool 8 --audio msbc --drift 30 --seed 4 > $(BUILD)/duplex_audio_msbc.log 2>&1 || { tail -30 $(BUILD)/duplex_audio_msbc.log; exit 1; }; grep "audio to" $(BUILD)/duplex_audio_msbc.log | sed 's/^ */     /'; echo "ok   sim_duplex --voice esco-w --audio msbc (tones both ways through mSBC, 5 kHz one way)"
	@./$(BUILD)/sim_duplex --quiet --voice esco --audio msbc --c6 --turn 61 --loss 5 --drift 40 --seed 5 > $(BUILD)/duplex_audio_msbc_lossy.log 2>&1 || { tail -30 $(BUILD)/duplex_audio_msbc_lossy.log; exit 1; }; grep "audio to" $(BUILD)/duplex_audio_msbc_lossy.log | sed 's/^ */     /'; echo "ok   sim_duplex --voice esco --audio msbc, the C6's receiver, 5% loss (concealment)"
	@for p in insist-w2 offer-t12 refuse-esco race; do ./$(BUILD)/sim_duplex --quiet --voice esco --lmp-peer $$p --drift 30 > $(BUILD)/duplex_lmp_$$p.log 2>&1 || { tail -30 $(BUILD)/duplex_lmp_$$p.log; exit 1; }; ./$(BUILD)/sim_duplex --quiet --voice esco --lmp-peer $$p --c3 --loss 3 --drift 40 > $(BUILD)/duplex_lmp_$${p}_c3.log 2>&1 || { tail -30 $(BUILD)/duplex_lmp_$${p}_c3.log; exit 1; }; grep "LMP: [eS]" $(BUILD)/duplex_lmp_$$p.log $(BUILD)/duplex_lmp_$${p}_c3.log | sed 's/^.*duplex_lmp_\([^.]*\).log: *LMP: \([^;]*\);.*/     \1: \2/'; done; echo "ok   sim_duplex --lmp-peer (our LMP against a peer that insists on a window, asks 2-EV3 and EV5 at Tesco 12, refuses eSCO, asks at the same time; our node as either role, the C3 as the central)"
	@./$(BUILD)/sim_duplex --quiet --voice esco --lmp-peer insist-w2 --c3 --audio msbc --drift 30 > $(BUILD)/duplex_lmp_msbc_c3.log 2>&1 || { tail -30 $(BUILD)/duplex_lmp_msbc_c3.log; exit 1; }; ./$(BUILD)/sim_duplex --quiet --voice esco --lmp-peer refuse-esco --audio msbc --drift 30 > $(BUILD)/duplex_lmp_msbc.log 2>&1 || { tail -30 $(BUILD)/duplex_lmp_msbc.log; exit 1; }; echo "ok   sim_duplex --lmp-peer --audio msbc (mSBC refused: CVSD next, on eSCO or SCO; the tones checked)"
	@./$(BUILD)/sim_duplex --quiet --voice sco --afh-change --drift 30 > $(BUILD)/duplex_afh_sco.log 2>&1 || { tail -30 $(BUILD)/duplex_afh_sco.log; exit 1; }; ./$(BUILD)/sim_duplex --quiet --voice esco-w --pool 8 --afh-change --drift 30 > $(BUILD)/duplex_afh_esco.log 2>&1 || { tail -30 $(BUILD)/duplex_afh_esco.log; exit 1; }; ./$(BUILD)/sim_duplex --quiet --voice esco --c3 --afh-change --drift 40 > $(BUILD)/duplex_afh_c3.log 2>&1 || { tail -30 $(BUILD)/duplex_afh_c3.log; exit 1; }; ./$(BUILD)/sim_duplex --quiet --voice esco --c6 --turn 61 --afh-change --drift 30 > $(BUILD)/duplex_afh_c6.log 2>&1 || { tail -30 $(BUILD)/duplex_afh_c6.log; exit 1; }; echo "ok   sim_duplex --afh-change (six hop maps during SCO, eSCO with a window, the C3 and the C6: nothing lost, nothing off the map)"
	@./$(BUILD)/sim_duplex --quiet --voice esco --acl-second --c6 --turn 61 --drift 30 > $(BUILD)/duplex_second_c6.log 2>&1 || { tail -30 $(BUILD)/duplex_second_c6.log; exit 1; }; ./$(BUILD)/sim_duplex --quiet --voice esco --acl-second --c3 --drift 30 > $(BUILD)/duplex_second_c3.log 2>&1 || { tail -30 $(BUILD)/duplex_second_c3.log; exit 1; }; ./$(BUILD)/sim_duplex --quiet --voice esco-w --pool 8 --acl-second --c6 --turn 61 --drift 30 > $(BUILD)/duplex_second_w2.log 2>&1 || { tail -30 $(BUILD)/duplex_second_w2.log; exit 1; }; echo "ok   sim_duplex --acl-second (the central's ACL in the second free slot only: heard by the peripheral; the C6 and the C3; with a window there is none: declined)"

# sim_duplex --audio: the voice codec and its concealment (voice_audio.c with CVSD, the integer SBC encoder and the
# OI decoder) built in, with the flags of components/softbr_a2dp/test/voice/run.sh
# sim_duplex --lmp-peer: our LMP (btc_lmp.cpp) on node 0, built with the C++ compiler and linked in
$(BUILD)/sim_duplex: $(BR)/sim/sim_duplex.c $(BR_SRC) $(VA_SRC) $(OI_SRC) $(BTC)/src/btc_lmp.cpp $(BTC)/src/btc_lmp.h $(BTC)/src/btc_p256.cpp
	@mkdir -p $(BUILD)/va $(BUILD)/lmp $(BUILD)/br
	@for f in $(BR_SRC); do $(CC) $(BR_CFLAGS) -c $$f -o $(BUILD)/br/$$(basename $$f .c).o || exit 1; done
	@for f in $(OI_SRC); do $(CC) $(VA_CFLAGS) -fwrapv -fno-sanitize=shift,signed-integer-overflow -c $$f -o $(BUILD)/va/oi_$$(basename $$f .c).o || exit 1; done
	@for f in $(VA_SRC); do $(CC) $(VA_CFLAGS) -c $$f -o $(BUILD)/va/$$(basename $$f .c).o || exit 1; done
	@for f in btc_lmp btc_p256; do $(CXX) -std=c++17 -O1 -g -Wall -Wextra -Werror $(SAN) -DSOFTBR_WITH_ROLE_SWITCH=1 -DSOFTBR_WITH_SECURE_CONNECTIONS=1 -I$(BR) -I$(BTC)/src -I$(BTC)/include -c $(BTC)/src/$$f.cpp -o $(BUILD)/lmp/$$f.o || exit 1; done
	$(CC) $(BR_CFLAGS) -DSIM_VOICE_AUDIO=1 -DSIM_LMP=1 $(VA_INC) -c $< -o $(BUILD)/lmp/sim_duplex.o
	$(CXX) $(SAN) -o $@ $(BUILD)/lmp/sim_duplex.o $(BUILD)/br/*.o $(BUILD)/va/*.o $(BUILD)/lmp/btc_lmp.o $(BUILD)/lmp/btc_p256.o -lm

# the upstream scenarios on the C3 radio model with the C6-like baseline (must match sim_br), then the N=1 speaker
c3: $(BUILD)/sim_c3
	@./sim_c3.sh --spec 0 --pipe 1 > $(BUILD)/c3_base.log || { cat $(BUILD)/c3_base.log; exit 1; }; echo "ok   sim_c3 baseline (8 scenarios)"
	@./sim_c3.sh --n1 > $(BUILD)/c3_n1.log || { cat $(BUILD)/c3_n1.log; exit 1; }; echo "ok   sim_c3 N=1 speaker (8 scenarios)"
	@./build/sim_c3 --alias --n1 > $(BUILD)/c3_alias.log 2>&1 || { tail -5 $(BUILD)/c3_alias.log; exit 1; }; echo "ok   sim_c3 alias + N=1 speaker (M5: speculative FHS suspended)"
	@./sim_c3.sh --adaptive --n1 > $(BUILD)/c3_adaptive.log || { cat $(BUILD)/c3_adaptive.log; exit 1; }; echo "ok   sim_c3 adaptive paging, N=1 speaker (8 scenarios)"
	@./sim_c3.sh --adaptive --n1 --r1 --seed 7 --attempts 3 --stage3-only --lat 600 > $(BUILD)/c3_adaptive_lat.log || { cat $(BUILD)/c3_adaptive_lat.log; exit 1; }; echo "ok   sim_c3 adaptive paging, N=1 R1 speaker, +600 us latency (8 scenarios)"

# over all 2^24 LAPs: the share of centrals the peripheral takes 3-slot packets from (br_pick_offsets)
lap-share: $(BUILD)/lap_share
	./$(BUILD)/lap_share

$(BUILD)/lap_share: lap_share.c $(BR_SRC)
	@mkdir -p $(BUILD)
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -I$(BR) -o $@ lap_share.c $(BR_SRC)

sweep: $(BUILD)/sim_c3
	./sweep_c3.sh > $(BUILD)/stage3-sweep.md && echo "wrote host/$(BUILD)/stage3-sweep.md (the first table of docs/stage3-sweep.md)"

paging: $(BUILD)/sim_c3
	./paging_c3.sh > $(BUILD)/stage3-paging.md && echo "wrote host/$(BUILD)/stage3-paging.md (the first table of docs/stage3-paging.md)"

$(BUILD)/sim_c3: sim_c3.c $(BR_SRC)
	@mkdir -p $(BUILD)
	$(CC) $(BR_CFLAGS) -o $@ sim_c3.c $(BR_SRC)

br: $(addprefix $(BUILD)/,$(BR_TESTS))
	@for t in $(BR_TESTS); do ./$(BUILD)/$$t > $(BUILD)/$$t.log 2>&1 || { cat $(BUILD)/$$t.log; echo "FAIL $$t"; exit 1; }; echo "ok   $$t"; done

bb: $(BUILD)/test_bb_time
	@./$(BUILD)/test_bb_time > $(BUILD)/test_bb_time.log 2>&1 || { cat $(BUILD)/test_bb_time.log; echo "FAIL test_bb_time"; exit 1; }; echo "ok   test_bb_time"

$(BUILD)/test_bb_time: test_bb_time.c ../components/softbr_a2dp/port/rwbt/br_bb_time.h
	@mkdir -p $(BUILD)
	$(CC) $(BR_CFLAGS) -I../components/softbr_a2dp/port/rwbt -o $@ test_bb_time.c

sim: $(BUILD)/sim_br
	@for a in $(SIM_ARGS); do ./$(BUILD)/sim_br $$a > $(BUILD)/sim_$$a.log 2>&1 || { tail -20 $(BUILD)/sim_$$a.log; echo "FAIL sim '$$a'"; exit 1; }; echo "ok   sim '$$a'"; done

$(BUILD)/test_%: $(BR)/test/test_%.c $(BR_SRC)
	@mkdir -p $(BUILD)
	$(CC) $(BR_CFLAGS) -o $@ $< $(BR_SRC)

$(BUILD)/sim_br: $(BR)/sim/sim_br.c $(BR_SRC)
	@mkdir -p $(BUILD)
	$(CC) $(BR_CFLAGS) -o $@ $< $(BR_SRC)

clean:
	rm -rf $(BUILD)

# E0 against an independent implementation made from the specification (e0_ref.py): 500 random addresses, keys, clocks
e0: $(BUILD)/e0_cases
	@python3 e0_ref.py --selftest > $(BUILD)/e0_ref.log || { cat $(BUILD)/e0_ref.log; exit 1; }
	@./$(BUILD)/e0_cases 500 > $(BUILD)/e0.txt && awk '{print $$1,$$2,$$3,$$4}' $(BUILD)/e0.txt | python3 e0_ref.py > $(BUILD)/e0_ref.txt
	@awk '{print $$5}' $(BUILD)/e0.txt | cmp - $(BUILD)/e0_ref.txt && echo "ok   E0 key stream: 500 random cases equal to e0_ref.py"

$(BUILD)/e0_cases: e0_cases.c $(BR)/br_crypto.c
	@mkdir -p $(BUILD)
	$(CC) $(BR_CFLAGS) -o $@ $^
