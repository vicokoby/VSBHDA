
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <dos.h>
#include <string.h>

#include "CONFIG.H"
#include "LINEAR.H"
#include "PTRAP.H"
#include "VMPU.H"
#if SOUNDFONT
#include "tsf/TSF.H"
#include "TSFEXT.H"
#endif

#if VMPU

extern struct globalvars gvars;

#define BUFSIZE 4096

#if SOUNDFONT
tsf* tsfrenderer = NULL;

struct VMPU_s {
    unsigned int widx;  /* current write index in buffer */
    unsigned int ridx;  /* current read index in buffer */
    int didx;           /* index for current msg data */
    unsigned char status;
    unsigned char channel;
    unsigned char prog[16]; /* current program of each channel, 0xff=unknown */
    unsigned char data[32]; /* data for current msg */
    unsigned char buffer[BUFSIZE];
};
static struct VMPU_s vmpu;

static const unsigned char gm_reset[4] = { 0x7E, 0x7F, 0x09, 0x01 };
//static const unsigned char gs_reset[9] = { 0x41, 0x10, 0x42, 0x12, 0x40, 0x00, 0x7F, 0x00, 0x41 };
#endif


/* 0x330: data port
 * 0x331: read: status port
 *       write: command port
 * status port ( like DOSBox, bits 0-5 are 1 ):
 * bit 6: 0=ready to write cmd or MIDI data; 1=interface busy ( never set: see below )
 * bit 7: 0=data ready to read; 1=no data at data port
 * command port:
 *  0xff: reset - triggers ACK (FE) to be read from data port
 *  0x3f: set to UART mode - triggers ACK (FE) to be read from data port
 *  every other command is acknowledged as well ( DOSBox does the same ), and the
 *  "request" commands 0xAB, 0xAC, 0xAD and 0xAF additionally return a byte.
 *
 * Behaviour copied from DOSBox, because games written for the MT-32 are known to
 * work with it:
 * - a read of the data port while nothing is queued returns 0xFE ( ACK ), so that
 *   loops like "while ( inp(0x330) != 0xFE )" end, even if the game didn't poll the status.
 * - the interface is never reported as busy. The MIDI data are buffered and are processed
 *   by the sound ISR; if a game waits for "not busy" with interrupts disabled ( e.g. while
 *   it uploads a bank of instruments ) the buffer can never be emptied and the game hangs.
 *   Data which doesn't fit into the buffer is dropped instead.
 */

#define MPU_ACK 0xFE
#define MPU_VERSION 0x15
#define MPU_REVISION 0x01
#define VMPU_SYSEX_KEEP 16 /* # of data bytes of a sysex message which are buffered; the rest is never used */
#define VMPU_STUCK_POLLS 100000 /* # of status reads in a row ( without any other access ) which are taken as "game waits for data" */

static uint8_t mpu_queue[16]; /* bytes to be read from the data port ( ACKs, replies ) */
static uint8_t mpu_qcnt = 0;
static uint32_t mpu_polls = 0;  /* consecutive status reads */
#ifdef _DEBUG
static uint32_t dbg_maxpolls = 0, dbg_unstuck = 0, dbg_bytes = 0, dbg_dropped = 0, dbg_sxbytes = 0, dbg_sxdropped = 0, dbg_sysex = 0;
#endif

static void mpu_queuebyte( uint8_t b )
//////////////////////////////////////
{
	if ( mpu_qcnt < sizeof(mpu_queue) )
		mpu_queue[mpu_qcnt++] = b;
}

static void mpu_command( uint8_t cmd )
//////////////////////////////////////
{
	switch ( cmd ) {
	case 0xff: /* reset: pending bytes are discarded */
		mpu_qcnt = 0;
		break;
	case 0xab: /* request and clear recording counter */
		mpu_queuebyte( MPU_ACK );
		mpu_queuebyte( 0 );
		return;
	case 0xac: /* request version */
		mpu_queuebyte( MPU_ACK );
		mpu_queuebyte( MPU_VERSION );
		return;
	case 0xad: /* request revision */
		mpu_queuebyte( MPU_ACK );
		mpu_queuebyte( MPU_REVISION );
		return;
	case 0xaf: /* request tempo */
		mpu_queuebyte( MPU_ACK );
		mpu_queuebyte( 100 );
		return;
	}
	mpu_queuebyte( MPU_ACK );
}

#if SOUNDFONT
static void mpu_put( uint8_t value )
////////////////////////////////////
{
	/* if the buffer is full the new byte is dropped; the old code wrapped widx
	 * onto ridx, which made the buffer look empty and lost all pending data.
	 */
	if ( ((vmpu.widx + 1) & (BUFSIZE-1)) != vmpu.ridx ) {
		vmpu.buffer[vmpu.widx++] = value;
		vmpu.widx &= BUFSIZE-1;
#ifdef _DEBUG
		dbg_bytes++;
#endif
	}
#ifdef _DEBUG
	else dbg_dropped++;
#endif
}
#endif

static void VMPU_Write(uint16_t port, uint8_t value)
////////////////////////////////////////////////////
{
#if SOUNDFONT
	static uint8_t insysex = 0; /* 1=inside a sysex message */
	static uint8_t sxcnt = 0;   /* # of data bytes of the current sysex message which have been buffered */
#endif
	mpu_polls = 0;
	if ( port == gvars.mpu + 1 ) {	/* command port? */
		dbgprintf(( "VMPU_Write(%X, %X) cmd\n", port, value ));
		mpu_command( value );
	} else {
#if SOUNDFONT
		/* The data are processed later by the sound ISR. A bank of instruments for the MT-32 is
		 * uploaded as many sysex messages with some hundred bytes each, which would overflow the
		 * buffer if the game sends them faster than the ISR runs. But only the first bytes of a
		 * sysex message are ever looked at ( the header ), so the rest isn't buffered at all.
		 * System realtime bytes ( except 0xFF ) are ignored by the parser anyway.
		 */
		if ( value >= 0xF8 && value != 0xFF )
			return;
		if ( value & 0x80 ) { /* a status byte also ends a sysex message which is still running */
#ifdef _DEBUG
			if ( value == 0xF0 ) dbg_sysex++;
#endif
			insysex = ( value == 0xF0 );
			sxcnt = 0;
			mpu_put( value );
		} else if ( insysex ) {
			if ( sxcnt < VMPU_SYSEX_KEEP ) {
				sxcnt++;
					mpu_put( value );
#ifdef _DEBUG
				dbg_sxbytes++;
#endif
			}
#ifdef _DEBUG
			else dbg_sxdropped++;
#endif
		} else {
			mpu_put( value );
		}
#endif
	}
	return;
}

static uint8_t VMPU_Read(uint16_t port)
///////////////////////////////////////
{
	/* data port? */
	if ( port == gvars.mpu ) {
		/* reading port 0x330 should reset MPU-401 interrupt status bit in mixer reg 0x82! */
		uint8_t rc = MPU_ACK; /* nothing queued: ACK, like DOSBox */
		mpu_polls = 0;
		if ( mpu_qcnt ) {
			rc = mpu_queue[0];
			mpu_qcnt--;
			memmove( mpu_queue, mpu_queue + 1, mpu_qcnt );
		}
		return rc;
	} else {
		/* status port
		 * bit 6: 1=interface busy ( never )
		 * bit 7: 1=no data
		 */
		if ( mpu_qcnt == 0 ) {
			/* If a game reads the status again and again without doing anything else, it waits for
			 * data which will never come ( e.g. the reply of an MT-32 to a sysex request ). A real
			 * interface would have answered, or the game would have given up after its timeout.
			 * Supply an ACK so that the game can't hang forever.
			 */
			if ( ++mpu_polls >= VMPU_STUCK_POLLS ) {
				mpu_polls = 0;
				mpu_queuebyte( MPU_ACK );
#ifdef _DEBUG
				dbg_unstuck++;
				dbgprintf(( "VMPU_Read(%X): %u status reads in a row, ACK supplied\n", port, VMPU_STUCK_POLLS ));
#endif
			}
#ifdef _DEBUG
			if ( mpu_polls > dbg_maxpolls ) dbg_maxpolls = mpu_polls;
#endif
		}
		return 0x3f | ( mpu_qcnt ? 0 : 0x80 );
	}
}

/* SB-MIDI data written with DSP cmd 0x38 (so-called "Normal" mode */

void VMPU_SBMidi_RawWrite( uint8_t value )
//////////////////////////////////////////
{
#if SOUNDFONT
    VMPU_Write( 0, value );
#endif
}

/* access of MIDI ports 0x330/0x331 */

static uint8_t VMPU_Acc(uint16_t port, uint8_t val, uint16_t flags)
///////////////////////////////////////////////////////////////////
{
    return (flags & TRAPF_OUT) ? (VMPU_Write(port, val), val) : VMPU_Read(port);
}

#if SOUNDFONT

static void reset(void)
///////////////////////
{
    memset(vmpu.prog, 0xff, sizeof(vmpu.prog));
    tsf_reset(tsfrenderer);
    tsf_channel_set_bank_preset(tsfrenderer, 9, 128, 0);
    tsf_set_volume(tsfrenderer, 1.0f);
}

/* process MIDI messages;
 * called during interrupt time - don't assume that
 * any message is "complete".
 */

void VMPU_Process_Messages(void)
////////////////////////////////
{
#ifdef _DEBUG
    int oldridx = vmpu.ridx;
#endif
    for ( ;vmpu.ridx != vmpu.widx; vmpu.ridx++, vmpu.ridx &= BUFSIZE-1 ) {
        /* system realtime messages (clock, active sensing, ...) may appear anywhere,
         * even inside another message, and must not change the current status.
         * 0xFF is kept as "reset" (see below).
         */
        if ( vmpu.buffer[vmpu.ridx] >= 0xF8 && vmpu.buffer[vmpu.ridx] != 0xFF )
            continue;
        /* a stray end-of-sysex without a running sysex is ignored */
        if ( vmpu.buffer[vmpu.ridx] == 0xF7 && vmpu.status != 0xF )
            continue;
        if ( (vmpu.buffer[vmpu.ridx] & 0x80) && vmpu.buffer[vmpu.ridx] != 0xF7 ) {
            vmpu.status = vmpu.buffer[vmpu.ridx] >> 4;
            vmpu.channel = vmpu.buffer[vmpu.ridx] & 0xf;
            vmpu.didx = 0;
        } else {
            switch ( vmpu.status ) {
            case 0xD: /* channel pressure +1 */
                tsf_channel_set_pressure(tsfrenderer, vmpu.channel, vmpu.buffer[vmpu.ridx] / 127.f);
                break;
            case 0xA: /* polyphonic key pressure +2, 1.byte is key, 2.byte is pressure value */
                if ( vmpu.didx == 0)
                    vmpu.data[0] = vmpu.buffer[vmpu.ridx];
                else {
                    vmpu.didx = -1;
                }
                break;
            case 0x8: /* note off +2 */
                if ( vmpu.didx == 0 )
                    vmpu.data[0] = vmpu.buffer[vmpu.ridx];
                else {
                    /* second byte (velocity) currently not used */
                    tsfext_note_off(tsfrenderer, vmpu.channel, vmpu.data[0]);
                    vmpu.didx = -1;
                }
                break;
            case 0x9: /* note on +2 */
                if ( vmpu.didx == 0)
                    vmpu.data[0] = vmpu.buffer[vmpu.ridx];
                else {
                    tsfext_note_on(tsfrenderer, vmpu.channel, vmpu.data[0], vmpu.buffer[vmpu.ridx] / 127.0f);
                    /* the MT-32 rhythm part (channel 10) ignores note offs and many games never send
                     * them for drums. Don't let looping drum samples sound forever.
                     */
                    if ( vmpu.channel == 9 && vmpu.buffer[vmpu.ridx] )
                        tsfext_release_loops(tsfrenderer, vmpu.channel, vmpu.data[0]);
                    vmpu.didx = -1;
                }
                break;
            case 0xE: /* pitch bend +2 */
                if ( vmpu.didx == 0)
                    vmpu.data[0] = vmpu.buffer[vmpu.ridx];
                else {
                    tsf_channel_set_pitchwheel(tsfrenderer, vmpu.channel, vmpu.data[0] | (vmpu.buffer[vmpu.ridx] << 7));
                    vmpu.didx = -1;
                }
                break;
            case 0xC: /* program change +1 */
                /* Games written for the MT-32 start sound effects without ever sending a note off,
                 * because the MT-32 effect timbres decay by themselves. With a General MIDI sound
                 * font these notes sustain/loop forever. A *different* program on the channel means
                 * the old notes are finished, so release them (normal release, no cut-off).
                 * Some games resend the same program all the time (tens of thousands of times in a
                 * log); this must not touch the notes which are still sounding.
                 */
                if ( vmpu.prog[vmpu.channel] != vmpu.buffer[vmpu.ridx] ) {
                    vmpu.prog[vmpu.channel] = vmpu.buffer[vmpu.ridx];
                    tsf_channel_note_off_all(tsfrenderer, vmpu.channel);
                }
                tsf_channel_set_presetnumber(tsfrenderer, vmpu.channel, vmpu.buffer[vmpu.ridx], vmpu.channel == 0x9);
                break;
            case 0xB:
             /* control change +2; channel mode msg if rsvd. controller numbers 120-127 are used
              * 1. byte is c(ontroller), 2. byte is v(alue.
              * c=120, v=0: all sounds off
              * c=121, v=0: all controllers reset
              * c=122, v=0/127: local control off/on
              * c=123, v=0: all notes off
              * c=124/125/126/127, v=0: omni mode off/on, mono mode on, poly mode on
              */
                if ( vmpu.didx == 0)
                    vmpu.data[0] = vmpu.buffer[vmpu.ridx];
                else {
                    tsf_channel_midi_control(tsfrenderer, vmpu.channel, vmpu.data[0], vmpu.buffer[vmpu.ridx]);
                    vmpu.didx = -1;
                }
                break;
            case 0xF: /* system +0 */
                switch ( vmpu.channel ) {
                case 0:
                    if ( vmpu.didx == 0 )
                        memset( vmpu.data, 0, sizeof( vmpu.data ) );
                    if (vmpu.buffer[vmpu.ridx] == 0xF7) {
                        /* sysex msg (41 xx 42 12 aaaaaa dd cc F7? (41=Roland, 42=GS synth, 12=sending)
                         * v2.1: also handle 41 xx 16 12 ... (16=MT-32?)
                         */
                        //if (vmpu.didx > 8 && vmpu.data[0] == 0x41 && vmpu.data[2] == 0x42 && vmpu.data[3] == 0x12 ) {
                        if (vmpu.didx > 8 && vmpu.data[0] == 0x41 && (vmpu.data[2] == 0x42 || vmpu.data[2] == 0x16 ) && vmpu.data[3] == 0x12 ) {
                            uint32_t addr = ((uint32_t)vmpu.data[4] << 16) + ((uint32_t)vmpu.data[5] << 8) + (uint32_t)vmpu.data[6];
                            dbgprintf(("sysex msg 0xF0: 41 %X %X 12 %6X %X", vmpu.data[1], vmpu.data[2], addr, vmpu.data[7] ));
                            switch( addr ) {
                            case 0x400004:
                                tsf_set_volume(tsfrenderer, ((vmpu.data[7] > 127) ? 127 : vmpu.data[7]) / 127.f);
                                dbgprintf((" (set GS volume)\n"));
                                break;
#ifdef _DEBUG
                            case 0x100000: dbgprintf((" (MT-32 set master tune, unsupported)\n")); break;
                            case 0x100001: dbgprintf((" (MT-32 set reverb mode, unsupported)\n")); break;
                            case 0x100002: dbgprintf((" (MT-32 set reverb time, unsupported)\n")); break;
                            case 0x100003: dbgprintf((" (MT-32 set reverb level, unsupported)\n"));break;
#endif
                            case 0x7f0000:
                                reset();
                                dbgprintf((" (MT-32 reset)\n"));
                            	break;
                            case 0x40007f:
                                if ( vmpu.data[7] == 0 ) { /* 0=GS reset (enter GS mode), 7F=gs "rereset" (exit GS mode) */
                                    reset();
                                    dbgprintf((" (GS reset)\n"));
                                    break;
                                }
                            default:
                                dbgprintf((" (unhandled)\n"));
                                break;
                            }
                        } else if (vmpu.didx > 5 && vmpu.data[0] == 0x7f && vmpu.data[1] == 0x7f && vmpu.data[2] == 0x04 && vmpu.data[3] == 0x01) {
                            /* msg 7f 7f 04 01 ll mm? */
                            tsf_set_volume(tsfrenderer, vmpu.data[5] / 127.f);
                            dbgprintf(("sysex msg 0xF0: 7F 7F 04 01 v=%X (set GM master vol)\n", vmpu.data[5]));
                        } else if ( !memcmp(vmpu.data, gm_reset, sizeof(gm_reset)) ) {
                            // TODO: Differentiate between GS and GM Resets.
                            reset();
                            dbgprintf(("sysex msg 0xF0: %X %X %X %X (GM reset)\n", vmpu.data[0], vmpu.data[1], vmpu.data[2], vmpu.data[3]));
                        }
#ifdef _DEBUG
                        else
                            dbgprintf(("unknown sysex msg 0xF0: %X %X %X %X\n", vmpu.data[0], vmpu.data[1], vmpu.data[2], vmpu.data[3]));
#endif
                        vmpu.didx = -1;
                    } else if ( vmpu.didx < sizeof( vmpu.data ) )
                        vmpu.data[vmpu.didx] = vmpu.buffer[vmpu.ridx];
#ifdef _DEBUG
                    else dbgprintf(("sysex msg 0xF0: %X %X %X %X [...] too long, %X ignored\n", vmpu.data[0], vmpu.data[1], vmpu.data[2], vmpu.data[3], vmpu.buffer[vmpu.ridx] ));
#endif
                    break;
                case 0xF: /* 0xff - in a midi file it's supposed to be start of a "meta event"! */
                    reset();
                    dbgprintf(("sysex msg 0xFF\n"));
                    break;
                //case 0x1: /* MIDI time code quarter frame */
                //case 0x2: /* song position ptr + LSB,MSB */
                //case 0x3: /* song select */
                default:
#ifdef _DEBUG
                    if ( vmpu.didx == 0 ) dbgprintf(("sysex msg %X\n", vmpu.channel | 0xF0 ));
#endif
                    break;
                }
                break;
            } /* end switch() */
            vmpu.didx++;
        } /* end if() */
    } /* end for() */
# ifdef _DEBUG
    if ( oldridx != vmpu.ridx ) {
        dbgprintf(("VMPU_Process_Msg: %u bytes processed, new ridx=%u\n", (vmpu.ridx > oldridx ? vmpu.ridx : vmpu.ridx+BUFSIZE) - oldridx, vmpu.ridx));
    }
# endif
}
#endif

static const PORT_TRAP_HANDLER MPU_ph[] = {
	VMPU_Acc, VMPU_Acc,
};

void VMPU_Init( int freq )
//////////////////////////
{
    if ( gvars.mpu )
        PTRAP_AddRange( gvars.mpu, 0x0003, MPU_ph );

#if SOUNDFONT
    if (!gvars.soundfont) ;
    else if ( tsfrenderer = tsf_load_filename(gvars.soundfont) ) {
        int channel = 0;
        memset( &vmpu, 0, sizeof (vmpu ) );
        memset( vmpu.prog, 0xff, sizeof(vmpu.prog) );
        printf("TSF: soundfont %s [presets=%d]\n", gvars.soundfont, tsf_get_presetcount(tsfrenderer) );
        if (gvars.voices != VOICES_DEFAULT)
            printf("TSF: voice limit=%d\n", gvars.voices);
        tsf_set_max_voices(tsfrenderer, gvars.voices);
        tsf_set_output(tsfrenderer, TSF_STEREO_INTERLEAVED, freq, 0);
        tsf_set_samplerate_output(tsfrenderer, freq );
        for (channel = 0; channel < 16; channel++)
            tsf_channel_midi_control(tsfrenderer, channel, 121, 0); /* 121 = reset controller */
        tsf_channel_set_bank_preset(tsfrenderer, 9, 128, 0); /* channel 9 set to 128 (percussion) */
    } else
        printf("Failed loading soundfont \"%s\"\n", gvars.soundfont);
#endif
}

void VMPU_Exit( void )
//////////////////////
{
#ifdef _DEBUG
    dbgprintf(( "VMPU_Exit: midi bytes buffered=%u dropped(buffer full)=%u, sysex msgs=%u ( data bytes buffered=%u, skipped=%u ), max status reads in a row=%u, ACKs supplied=%u\n",
               dbg_bytes, dbg_dropped, dbg_sysex, dbg_sxbytes, dbg_sxdropped, dbg_maxpolls, dbg_unstuck ));
#endif
#if SOUNDFONT
    if ( tsfrenderer) {
        tsf *tmp = tsfrenderer;
        tsfrenderer = NULL; /* disables rendering in isr */
        tsf_close( tmp );
    }
#endif
}


#endif
