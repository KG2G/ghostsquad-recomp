// MCPX APU (audio processing unit) at 0xFE800000, IRQ 5.
//
// Modelled: the front end (FE) method interface DSOUND drives through PIO writes
// at +0x20000, voice lists and the in-memory voice structures, notifiers,
// interrupts, and the voice processor (VP): PCM 8/16/24/32-bit and Xbox ADPCM,
// buffer (SGE) and stream (SSL) voices, looping, pitch, amplitude/filter
// envelopes, per-mixbin volumes, multipass submixes.
//
// Not modelled: the GP/EP DSPs (effects, AC-3 encoding). Their DSP code is accepted
// and ignored; the output is a stereo downmix of the VP mixbins, played through SDL
// (and optionally written to a WAV file). The one effect used, the I3DL2 room
// reverb (mixbin 10), is replaced by a generic stereo reverb fed from that send.
#pragma once

namespace gsq::audio::apu {

// `play` opens an SDL audio device (otherwise audio is only produced for GSQUAD_WAV).
void init(bool play);
// Stops the mixing thread and closes the audio device (before SDL_Quit).
void shutdown();
// The pause menu: no sound is made while paused (what was queued is dropped).
void set_paused(bool paused);
// Output volume (1 = 100%), live.
// The game's sound effects and voices silenced, its music not (faded out over ~50 ms; back likewise) while a game screen covers what the game does
// behind it (training.cpp: the arcade's way into the Combat Exercise behind its loading picture).
void set_game_muted(bool muted);
void set_volume(float v);
// Music (the game's stereo stream buffers: music, movie sound) and sound effects (everything
// else, voices included), each relative to the output volume; live.
void set_music_volume(float v);
void set_sfx_volume(float v);
// The sound request the game's sound thread is running (hooks.cpp), for GSQUAD_DUMP_VOICES (testing).
void set_request_tag(uint32_t cmd);
// The sound sequence being started and the game frame its request was posted at (GSQUAD_DUMP_VOICES).
void set_sequence_tag(uint32_t cmd, int posted_frame);

}  // namespace gsq::audio::apu
