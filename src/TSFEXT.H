
/* TSFEXT.H: VSBHDA extensions for TinySoundFont ( tsf/TSF.H ), which is kept unmodified.
 *
 * Games written for the Roland MT-32 ( and slow CPUs ) need a few things which a General MIDI
 * synthesizer doesn't do by itself:
 * - they never send note offs for their sound effects and drums ( MT-32 timbres decay by
 *   themselves ), send note offs for fewer notes than they started, and re-strike keys which are
 *   still held. With a soundfont such voices would sound forever and use up all voices.
 * - the synthesizer output should follow the SB mixer volume and must not be hard clipped.
 * - the number of voices has to be reduced if the cpu can't render them all in time.
 *
 * Usage: the declarations are available when this file is included after "tsf/TSF.H".
 * The implementation needs the internals of TSF.H, so it is compiled in the same translation
 * unit as the TSF implementation ( see TSF.C: TSFEXT_IMPLEMENTATION is defined there ).
 */

#ifndef TSFEXT_H
#define TSFEXT_H

#ifdef __cplusplus
extern "C" {
#endif

/* MT-32 related: use these instead of tsf_channel_note_on/_off */
int  tsfext_note_on( tsf* f, int channel, int key, float vel );
void tsfext_note_off( tsf* f, int channel, int key );
void tsfext_release_loops( tsf* f, int channel, int key );

/* output: use instead of tsf_render_short; applies the post gain and a peak limiter */
void tsfext_render_short( tsf* f, short* buffer, int samples, int flag_mixing );
void tsfext_set_postgain( tsf* f, float gain );

/* cpu governor: reduce the number of active voices to cap ( > 0 ) */
void tsfext_set_voice_cap( tsf* f, int cap );

#ifdef __cplusplus
}
#endif

#endif

#ifdef TSFEXT_IMPLEMENTATION

/* a voice which is in its release phase and has faded below this level ( -60 dB ) is
 * inaudible but would still use up a voice and cpu time for the rest of the ( often long ) release. */
#ifndef TSFEXT_RELEASE_CUTOFF
#define TSFEXT_RELEASE_CUTOFF 0.001f
#endif

/* peak limiter for the synthesizer output.
 * Summing many voices easily exceeds full scale. Hard clipping (or a static waveshaper) then
 * creates harsh harmonic distortion, which is what "saturated" sounds like. Instead the gain is
 * lowered smoothly: the peak of each block is known before it is converted, so the gain reaches
 * the needed value within a few frames (a rare sample inside that short ramp may still touch
 * full scale and is caught by the final clamp) and recovers slowly afterwards.
 * Signals below the ceiling are passed through bit-exact and without any extra cost. */
#ifndef TSFEXT_LIMITER_CEILING
#define TSFEXT_LIMITER_CEILING 0.9f   /* max. output level, 1.0 = full scale */
#endif
#ifndef TSFEXT_LIMITER_RELEASE
#define TSFEXT_LIMITER_RELEASE 0.004f /* gain recovered per block (<= 128 frames) */
#endif

static float tsfext_limiter_gain = 1.0f;
static float tsfext_post_gain = 1.0f;

/* release *all* voices of this channel/key, not only the ones of the oldest note on
 * ( what tsf_channel_note_off does ). With that behaviour N note ons on the same key need
 * N note offs, so any unbalanced stream leaves voices stuck in their sustain phase until
 * all voices are used up.
 */
void tsfext_note_off( tsf* f, int channel, int key )
////////////////////////////////////////////////////
{
	struct tsf_voice *v = f->voices, *vEnd = v + f->voiceNum;
	int sustain;
	if ( !f->channels || channel >= f->channels->channelNum ) return;
	sustain = f->channels->channels[channel].sustain;
	for ( ; v != vEnd; v++ ) {
		if ( v->playingPreset == -1 || v->playingChannel != channel || v->playingKey != key || v->ampenv.segment >= TSF_SEGMENT_RELEASE || v->heldSustain ) continue;
		/* Don't turn off if sustain is active, just mark as held by sustain so we don't forget it */
		if ( sustain )
			v->heldSustain = 1;
		else
			tsf_voice_end( f, v );
	}
}

/* Make sure that enough voices are free for the new note, so that it is never dropped.
 * If all voices are in use ( the number of voices is limited ), the cheapest voices to lose are
 * taken: the quietest of those which are fading out, then the oldest of the others.
 */
static void tsfext_makeroom( tsf* f, int preset_index, int key, float vel )
///////////////////////////////////////////////////////////////////////////
{
	short midiVelocity = (short)( vel * 127 );
	int need = 0, nfree = 0;
	struct tsf_region *region, *regionEnd;
	struct tsf_voice *v, *vEnd = f->voices + f->voiceNum, *victim;

	if ( !f->maxVoiceNum ) return; /* dynamic allocation: voices are added as needed */
	if ( preset_index < 0 || preset_index >= f->presetNum ) return;
	for ( region = f->presets[preset_index].regions, regionEnd = region + f->presets[preset_index].regionNum; region != regionEnd; region++ )
		if ( key >= region->lokey && key <= region->hikey && midiVelocity >= region->lovel && midiVelocity <= region->hivel )
			need++;
	for ( v = f->voices; v != vEnd; v++ )
		if ( v->playingPreset == -1 ) nfree++;
	while ( nfree < need ) {
		float bestLevel = 0.0f;
		int bestIndex = 0x7FFFFFFF;
		victim = TSF_NULL;
		for ( v = f->voices; v != vEnd; v++ )
			if ( v->playingPreset != -1 && v->ampenv.segment >= TSF_SEGMENT_RELEASE && ( !victim || v->ampenv.level < bestLevel ) )
				victim = v, bestLevel = v->ampenv.level;
		if ( !victim )
			for ( v = f->voices; v != vEnd; v++ )
				if ( v->playingPreset != -1 && v->playIndex < bestIndex )
					victim = v, bestIndex = v->playIndex;
		if ( !victim ) break;
		tsf_voice_kill( victim );
		nfree++;
	}
}

int tsfext_note_on( tsf* f, int channel, int key, float vel )
/////////////////////////////////////////////////////////////
{
	if ( !f->channels || channel >= f->channels->channelNum ) return 1;
	if ( vel <= 0.0f ) {
		tsfext_note_off( f, channel, key );
		return 1;
	}
	/* a key that is struck again while it is still held is a retrigger. Release the old
	 * voices of this key first, otherwise every retrigger without a matching note off
	 * ( very common with games written for the MT-32 ) leaves one more voice sounding forever.
	 */
	tsfext_note_off( f, channel, key );
	tsfext_makeroom( f, f->channels->channels[channel].presetIndex, key, vel );
	return tsf_channel_note_on( f, channel, key, vel );
}

/* percussion that is fire-and-forget ( the MT-32 rhythm part ignores note offs ) must not
 * loop forever. Release the looping voices of this key, non looping ones end by themselves.
 */
void tsfext_release_loops( tsf* f, int channel, int key )
/////////////////////////////////////////////////////////
{
	struct tsf_voice *v = f->voices, *vEnd = v + f->voiceNum;
	for ( ; v != vEnd; v++ )
		if ( v->playingPreset != -1 && v->playingChannel == channel && v->playingKey == key && v->ampenv.segment < TSF_SEGMENT_RELEASE && v->loopStart < v->loopEnd )
			tsf_voice_end( f, v );
}

/* CPU governor support. Victims, cheapest to lose first: voices that are already fading
 * out (quietest first, killed at once), then the oldest sustained voices (fast release, no click).
 */
void tsfext_set_voice_cap( tsf* f, int cap )
////////////////////////////////////////////
{
	char picked[512];
	int active = tsf_active_voice_count( f ), nrelease = 0, maxrelease = cap / 4;
	struct tsf_voice *v, *vEnd, *victim;
	if ( cap < 1 || f->voiceNum > (int)sizeof(picked) ) return;
	if ( maxrelease < 6 ) maxrelease = 6;
	TSF_MEMSET( picked, 0, sizeof(picked) );
	vEnd = f->voices + f->voiceNum;
	/* Release tails of notes which are already over ( long ones, like piano, and several layers per
	 * note ) can take most of the voices and are mostly masked by the new notes. Keep only the
	 * loudest few; the quietest ones go first.
	 */
	for ( v = f->voices; v != vEnd; v++ )
		if ( v->playingPreset != -1 && v->ampenv.segment >= TSF_SEGMENT_RELEASE ) nrelease++;
	while ( nrelease > maxrelease ) {
		float bestLevel = 0.0f;
		victim = TSF_NULL;
		for ( v = f->voices; v != vEnd; v++ )
			if ( v->playingPreset != -1 && v->ampenv.segment >= TSF_SEGMENT_RELEASE && ( !victim || v->ampenv.level < bestLevel ) )
				victim = v, bestLevel = v->ampenv.level;
		if ( !victim ) break;
		tsf_voice_kill( victim );
		nrelease--; active--;
	}
	for ( ; active > cap; ) {
		float bestLevel = 0.0f;
		int bestIndex = 0x7FFFFFFF;
		victim = TSF_NULL;
		for ( v = f->voices; v != vEnd; v++ )
			if ( v->playingPreset != -1 && !picked[v - f->voices] && v->ampenv.segment >= TSF_SEGMENT_RELEASE && ( !victim || v->ampenv.level < bestLevel ) )
				victim = v, bestLevel = v->ampenv.level;
		if ( victim ) {
			tsf_voice_kill( victim );
			active--;
			continue;
		}
		for ( v = f->voices; v != vEnd; v++ )
			if ( v->playingPreset != -1 && !picked[v - f->voices] && v->playIndex < bestIndex )
				victim = v, bestIndex = v->playIndex;
		if ( !victim ) break;
		picked[victim - f->voices] = 1;
		tsf_voice_endquick( f, victim );
		active--; /* it is still rendered for a few ms, but is gone for the cap */
	}
}

void tsfext_set_postgain( tsf* f, float gain )
//////////////////////////////////////////////
{
	(void)f;
	tsfext_post_gain = ( gain < 0.0f ? 0.0f : gain );
}

/* kill voices in release which are inaudible */
static void tsfext_cut_tails( tsf* f )
///////////////////////////////////////
{
	struct tsf_voice *v = f->voices, *vEnd = v + f->voiceNum;
	for ( ; v != vEnd; v++ )
		if ( v->playingPreset != -1 && v->ampenv.segment == TSF_SEGMENT_RELEASE && tsf_decibelsToGain( v->noteGainDB ) * v->ampenv.level < TSFEXT_RELEASE_CUTOFF )
			tsf_voice_kill( v );
}

static void tsfext_limit_block( float* s, int n )
/////////////////////////////////////////////////
{
	float peak = 0.0f, need = 1.0f, g0 = tsfext_limiter_gain, g1, step;
	int i, ramp;
	for ( i = 0; i < n; i++ ) {
		float a = ( s[i] < 0.0f ? -s[i] : s[i] );
		if ( a > peak ) peak = a;
	}
	if ( peak > TSFEXT_LIMITER_CEILING ) need = TSFEXT_LIMITER_CEILING / peak;
	if ( need < g0 ) { g1 = need; ramp = ( n < 64 ? n : 64 ); }                      /* attack: fast */
	else { g1 = g0 + TSFEXT_LIMITER_RELEASE; if ( g1 > need ) g1 = need; ramp = n; } /* release: slow */
	tsfext_limiter_gain = g1;
	if ( g0 == 1.0f && g1 == 1.0f ) return;
	step = ( g1 - g0 ) / (float)ramp;
	for ( i = 0; i < ramp; i++ ) s[i] *= g0 + step * (float)i;
	for ( ; i < n; i++ ) s[i] *= g1;
}

/* same as tsf_render_short, plus: inaudible release tails are cut, the post gain is applied
 * and the peak limiter is used.
 */
void tsfext_render_short( tsf* f, short* buffer, int samples, int flag_mixing )
///////////////////////////////////////////////////////////////////////////////
{
	float outputSamples[TSF_RENDER_SHORTBUFFERBLOCK];
	int channels = ( f->outputmode == TSF_MONO ? 1 : 2 ), maxChannelSamples = TSF_RENDER_SHORTBUFFERBLOCK / channels;
	while ( samples > 0 ) {
		int channelSamples = ( samples > maxChannelSamples ? maxChannelSamples : samples );
		short* bufferEnd = buffer + channelSamples * channels;
		float *floatSamples = outputSamples;
		tsfext_cut_tails( f );
		tsf_render_float( f, floatSamples, channelSamples, TSF_FALSE );
		samples -= channelSamples;
		if ( tsfext_post_gain != 1.0f ) {
			int i, n = channelSamples * channels;
			for ( i = 0; i < n; i++ ) floatSamples[i] *= tsfext_post_gain;
		}
		tsfext_limit_block( floatSamples, channelSamples * channels );

		if ( flag_mixing )
			while ( buffer != bufferEnd ) {
				float v = *floatSamples++;
				int vi = *buffer + ( v < -1.00004566f ? (int)-32768 : ( v > 1.00001514f ? (int)32767 : (int)( v * 32767.5f ) ) );
				*buffer++ = ( vi < -32768 ? (short)-32768 : ( vi > 32767 ? (short)32767 : (short)vi ) );
			}
		else
			while ( buffer != bufferEnd ) {
				float v = *floatSamples++;
				*buffer++ = ( v < -1.00004566f ? (short)-32768 : ( v > 1.00001514f ? (short)32767 : (short)( v * 32767.5f ) ) );
			}
	}
}

#endif /* TSFEXT_IMPLEMENTATION */
