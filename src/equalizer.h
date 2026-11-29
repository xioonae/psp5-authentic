/* psp5 authentic – the equalizer of the music player.
 *
 * The PSP's own equalizer (Settings > Sound Settings, the ♪ button of the XMB) belongs to the XMB's music player: it does nothing to the sound that a program sends out itself
 * (found when the maintainer changed it in the player and heard no difference). So the player has one of its own: a few peaking filters on the sound before it goes out, with
 * four presets that follow the PSP's names. Sony does not publish the curves of its presets: these are psp5's own approximations of what the manual says of them
 * (Heavy: stronger, highs and lows up; Pops: the middle up, for voices; Jazz: livelier, highs and lows up; Unique: the highs and lows lifted so that quiet things come through). */
#ifndef EQUALIZER_H
#define EQUALIZER_H

#define EQ_PRESETS 5 /* 0 = off, 1 = Heavy, 2 = Pops, 3 = Jazz, 4 = Unique (the order of the PSP's own) */
#define EQ_BANDS   5

typedef struct {
    int preset;                  /* 0 = off: the sound goes through as it is */
    int rate;                    /* the sample rate the filters are made for */
    int nb;                      /* the bands that are in use (a band near or above half the sample rate is left out) */
    float gain;                  /* the level before the filters, which takes the boost away that the filters add, so that a loud song does not clip */
    float b0[EQ_BANDS], b1[EQ_BANDS], b2[EQ_BANDS], a1[EQ_BANDS], a2[EQ_BANDS];
    float z1[2][EQ_BANDS], z2[2][EQ_BANDS]; /* what the filters remember of the left and the right channel */
} Equalizer;

/* The filters of `preset` (0 to 4; anything else is 0) for sound of `rate` samples a second (the remembered sound is kept, so that a change in the middle of a song does not click more than it must). */
void eq_set(Equalizer *e, int preset, int rate);
/* Forgets the sound that was filtered (a new song). */
void eq_reset(Equalizer *e);
/* 1 if the sound is changed (a preset is on and there are bands). */
int eq_active(const Equalizer *e);
/* `frames` frames of stereo sound (left, right, left, right ...) from `in` to `out` (they may be the same). With the equalizer off this is a copy and not a bit differs. */
void eq_process(Equalizer *e, const short *in, short *out, int frames);
/* The gain in dB of the preset's band `band` (0 to EQ_BANDS - 1), and the centre of the band in Hz: for tests and for the docs. */
float eq_band_db(int preset, int band);
float eq_band_hz(int band);

#endif
