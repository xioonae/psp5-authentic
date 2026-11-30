/* psp5 authentic – the equalizer of the music player (see equalizer.h). Five peaking filters (the "RBJ" biquad of the audio EQ cookbook), one for each band, in a row, on each channel. */
#include <math.h>
#include <string.h>
#include "equalizer.h"

#define PI_F 3.14159265f
#define EQ_Q 1.0f /* the width of a band: about an octave, the bands are an octave and a half apart */

static const float BAND_HZ[EQ_BANDS] = { 100, 300, 1000, 3000, 10000 };
/* dB in each band for Off, Heavy, Pops, Jazz, Unique */
static const float BAND_DB[EQ_PRESETS][EQ_BANDS] = {
    { 0, 0, 0, 0, 0 },
    { 9, 4.5f, -1.5f, 3, 6 },
    { -1.5f, 3, 6, 3, -1.5f },
    { 4.5f, 1.5f, -1.5f, 4.5f, 7.5f },
    { 7.5f, 0, -4.5f, 4.5f, 9 },
};

float eq_band_db(int preset, int band)
{
    return preset >= 0 && preset < EQ_PRESETS && band >= 0 && band < EQ_BANDS ? BAND_DB[preset][band] : 0;
}

float eq_band_hz(int band)
{
    return band >= 0 && band < EQ_BANDS ? BAND_HZ[band] : 0;
}

void eq_reset(Equalizer *e)
{
    memset(e->z1, 0, sizeof(e->z1));
    memset(e->z2, 0, sizeof(e->z2));
}

void eq_set(Equalizer *e, int preset, int rate)
{
    if (preset < 0 || preset >= EQ_PRESETS || rate <= 0)
        preset = 0;
    e->preset = preset;
    e->rate = rate;
    e->nb = 0;
    e->gain = 1;
    if (!preset)
        return;
    float top = 0;
    for (int b = 0; b < EQ_BANDS; b++) {
        float db = BAND_DB[preset][b];
        if (BAND_HZ[b] > 0.4f * rate)
            continue; /* too near the top of what this sound has: the filter would not behave */
        if (db > top)
            top = db;
        float a = powf(10.0f, db / 40.0f);
        float w0 = 2 * PI_F * BAND_HZ[b] / rate, alpha = sinf(w0) / (2 * EQ_Q), c = cosf(w0);
        float a0 = 1 + alpha / a;
        int n = e->nb++;
        e->b0[n] = (1 + alpha * a) / a0;
        e->b1[n] = -2 * c / a0;
        e->b2[n] = (1 - alpha * a) / a0;
        e->a1[n] = -2 * c / a0;
        e->a2[n] = (1 - alpha / a) / a0;
    }
    e->gain = powf(10.0f, -0.6f * top / 20.0f); /* 60 % of the largest boost is taken off in front of the filters */
}

int eq_active(const Equalizer *e)
{
    return e->preset != 0 && e->nb > 0;
}

void eq_process(Equalizer *e, const short *in, short *out, int frames)
{
    if (!eq_active(e)) {
        if (out != in)
            memmove(out, in, (size_t)frames * 2 * sizeof(short));
        return;
    }
    const int nb = e->nb;
    const float gain = e->gain;
    for (int i = 0; i < frames; i++) {
        for (int c = 0; c < 2; c++) {
            float x = (float)in[i * 2 + c] * gain;
            for (int b = 0; b < nb; b++) { /* transposed direct form II */
                float y = e->b0[b] * x + e->z1[c][b];
                e->z1[c][b] = e->b1[b] * x - e->a1[b] * y + e->z2[c][b];
                e->z2[c][b] = e->b2[b] * x - e->a2[b] * y;
                x = y;
            }
            out[i * 2 + c] = x >= 32767.0f ? 32767 : x <= -32768.0f ? -32768 : (short)(x >= 0 ? x + 0.5f : x - 0.5f);
        }
    }
    /* a quiet end of a song would leave numbers that are too small for the float unit: they are made zero once a block */
    for (int c = 0; c < 2; c++)
        for (int b = 0; b < nb; b++) {
            if (fabsf(e->z1[c][b]) < 1e-18f)
                e->z1[c][b] = 0;
            if (fabsf(e->z2[c][b]) < 1e-18f)
                e->z2[c][b] = 0;
        }
}
