#!/usr/bin/env python3
"""A small demo song for the wasm port, written with tools/k64gen.py (no plugin, no GUI).

python3 wasm/example/make-demo.py [out-dir]   ->   <out-dir>/64k2Patch.h + 64k2Song.h (default wasm/example/demo/)

Eight bars of minor-key electro at 124 BPM, then a two-bar tail: a pitch-swept kick, an offbeat hat, a dry clap, a plucked
resonant saw bass and a detuned saw pad, with a stereo reverb on the pad and the clap. Five channels, ~20 nodes per voice.
The helpers below (env, osc, bq, ...) are the idioms a k64gen patch is usually built from; the parameter mappings
(t_adsr, f_map, q_map, hz, ...) are k64gen's, taken from SynthNode.cpp.
"""
import os, sys
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', 'tools'))
sys.dont_write_bytecode = True
from k64gen import *

BPM = 124
BEAT = 60 / BPM
BARS = 8
CH = dict(kick=0, hat=1, clap=2, bass=3, pad=4)

P = Patch()
V = lambda t, *r, mode=None: P.n(t, *r, mode=mode, voice=True)      # a per-voice node
G = lambda t, *r, mode=None: P.n(t, *r, mode=mode, voice=False)     # a global node
ST = lambda l, r: (float(l), float(r))                                # a stereo constant


def env(a, d, s, r, gain=1.0, exp=True):
    return V('ADSR', t_adsr(a), t_adsr(d), s, t_adsr(r), gain, mode=ADSR_EXP if exp else 0)


def osc(wave, gain=1.0, f=None, trans=0.0, detune=0.0, color=1.0, unison=0, udetune=0.0):
    """an oscillator at the voice's pitch (f=None) or at a fixed / modulated frequency f (see hz())"""
    mode = wave | (unison << 8) | (VOICEFREQ if f is None else 0)
    return V('OSCILLATOR', 0.0 if f is None else f, 0.0, color, trans, detune, gain, udetune, mode=mode)


def bq(x, mode, f, q=.707, voice=True):
    return (V if voice else G)('BQFILTER', x, f if isinstance(f, Node) else f_map(f), q_map(q), db_in(0), mode=mode)


def add(*xs):
    out = xs[0]
    for x in xs[1:]: out = V('ADD', out, x)
    return out


def mul(a, b, voice=True):
    return (V if voice else G)('MUL', a, b)


def instrument(ch, sig, gate, poly=8):
    """a voice graph -> a channel: the VOICEROOT frees the voice when `gate` (its envelope) has died away"""
    P.voicemanager(ch, V('VOICEROOT', sig, 1.0, V('EVENTSIGNAL', gate)), poly=poly)


# ---- instruments ---------------------------------------------------------------------------------------------------------
def kick():
    pe, amp = env(0, .05, 0, .01), env(0, .30, 0, .03)
    body = mul(osc(SINE, f=add(mul(pe, hz(160)), hz(48))), amp)
    click = mul(bq(V('NOISEGEN', 0.0, 1.0), BPBW, 3000, 1.0), env(0, .006, 0, .002, .3))
    instrument(CH['kick'], V('CLIP', V('DISTORTION', mul(add(body, click), 1.4), .5, db_in(0), mode=OD), .95), amp)


def hat():
    amp = env(0, .05, 0, .01)
    instrument(CH['hat'], mul(mul(bq(V('NOISEGEN', 0.0, 1.0), HP, 7500, 1.0), amp), V('VOICE_ATTACKVELOCITY', 1.0)), amp)


def clap():
    amp = env(0, .16, 0, .03)
    x = mul(bq(V('NOISEGEN', 0.0, 1.0), BPQ, 1400, 1.2), amp)
    instrument(CH['clap'], mul(x, 1.6), amp)


def bass():
    amp, pl = env(.003, .25, .5, .06, exp=False), env(0, .12, 0, .03)
    saws = osc(AATRISAW, .5, unison=1, udetune=ST(.3, .45))
    f = add(f_map(300), mul(pl, .30))
    x = V('BQFILTER', saws, f, q_map(3.0), db_in(0), mode=LP)
    x = add(mul(x, amp), mul(osc(SINE, .45, trans=semis(-12)), amp))
    instrument(CH['bass'], V('DISTORTION', x, .4, db_in(0), mode=OD), amp)


def pad():
    amp = env(.4, 0, 1.0, .8, exp=False)
    src = osc(AATRISAW, .25, unison=2, udetune=ST(.5, .7))
    lfo = G('LFO', lfo_hz(.25), ST(0, .25), 1.0, 1.0, mode=SINE | LFO_BIPOLAR)
    x = V('BQFILTER', src, add(f_map(1400), mul(lfo, .05)), q_map(1.0), db_in(0), mode=LP)
    instrument(CH['pad'], mul(x, amp), amp, poly=16)


for f in (kick, hat, clap, bass, pad): f()

# ---- mix: channel gains, a reverb on pad + clap, a soft clip --------------------------------------------------------------
GAIN = dict(kick=.56, hat=.5, clap=.9, bass=.155, pad=.12)
for part, ch in CH.items():
    P.channel(ch, G('MUL', ('NC', ch), GAIN[part]))
sends = G('MULTIADD', G('MUL', ('CR', CH['pad']), .6), G('MUL', ('CR', CH['clap']), .3))
room = G('REVERB', bq(sends, HP, 200, .7, voice=False), .75, .7, .5, 1.0, 1.0)
mix = G('MULTIADD', *[('CR', ch) for ch in CH.values()], G('MUL', room, .5))
P.build(G('CLIP', G('SHAPER', mix, .1), .9), 1.0)

# ---- the score --------------------------------------------------------------------------------------------------------------
S = Song(BPM, (BARS + 2) * 4 * BEAT)
t = lambda bar, beat: (bar * 4 + beat) * BEAT
ST32 = BEAT / 8                       # note lengths in 32nds: every event on one grid, so the compact pack stores small row deltas
for bar in range(BARS):
    for b in range(4):
        S.note(CH['kick'], t(bar, b), 36, 110, 2 * ST32)
        S.note(CH['hat'], t(bar, b + .5), 42, 70 + 30 * (b % 2), ST32)
        if bar >= 2 and b in (1, 3): S.note(CH['clap'], t(bar, b), 39, 100, 2 * ST32)
CHORDS = [(57, 60, 64), (53, 57, 60), (48, 52, 55), (55, 59, 62)]     # Am F C G
BASS = [0, 0, 12, 0, 0, 7, 0, 10]                                    # offsets from the chord root, in 8ths
for bar in range(BARS):
    root = CHORDS[(bar // 2) % 4][0] - 24
    for i, o in enumerate(BASS):
        S.note(CH['bass'], t(bar, i / 2), root + o, 90 + 20 * (i % 2 == 0), 3 * ST32)
    if bar % 2 == 0:
        for n in CHORDS[(bar // 2) % 4]:
            S.note(CH['pad'], t(bar, 0), n, 90, 8 * BEAT - ST32)
S.note(CH['kick'], t(BARS, 0), 36, 120, 2 * ST32)                        # the last hit, then the reverb's tail

out = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else os.path.join(HERE, 'demo'))
os.makedirs(out, exist_ok=True)
print('patch', P.export(os.path.join(out, '64k2Patch.h')))
print('song', S.export(os.path.join(out, '64k2Song.h')))
