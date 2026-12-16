"""k64gen: write 64klang3 player-mode patch + song headers (64k2Patch.h, 64k2Song.h) from Python, no GUI.

The format is what upstream SynthController::exportPatch / exportSong write and what Synth.cpp (_64klang_Init,
CreateNodes, ProcessStream) reads in player mode (upstream 29ef1a3, 64klang3/src/core):

Patch = a WORD array (SynthNodes). Each node: info WORD = id | numRefs << 8 | global << 15, then numRefs WORD offsets of
its input nodes, then (if the node type has a mode) the mode inline: 1 WORD, 2 for VOICEMANAGER (low word first).
Layout the player relies on: SYNTHROOT at offset 0 (2 refs), the 16 CHANNELROOTs right after it (3 words each), then the
16 NOTECONTROLLERs (1 + #voicemanagers words each), then any nodes. Then the constants: mono floats (2 WORDs, low first)
from SynthMonoConstantOffset, stereo pairs (4 WORDs) from SynthStereoConstantOffset up to SynthMaxOffset. Voice nodes
(global flag 0) are instantiated per voice by the VOICEMANAGER from its first ref (a VOICEROOT).
The *_SKIP defines cut the engine to the features used; they also fix the layout (ADSR_SKIP_TRIGGER_GATE is always set
here: ADSR has 5 refs: attack decay sustain release gain).

Song = BYTE stream: float BPM, u32 length (samples), u32 frame size (samples), u32 delta-encoded byte count, then per
stream an info DWORD (numValues | cc << 16 | type << 24 | channel << 28; type 0 note off, 1 note on, 3 cc), the
timestamps (in frames) as three byte planes (low, mid, high), the values (note / cc value), and for note on the
velocities; 0xffffffff ends the list. Everything after the 16 header bytes up to the terminator is delta-encoded.
"""
import math, struct

SR = 44100
IDS = {n: i for i, n in enumerate(
    'SYNTHROOT CHANNELROOT NOTECONTROLLER VOICEMANAGER VOICEROOT ADSR LFO OSCILLATOR NOISEGEN BQFILTER ONEPOLEFILTER '
    'ONEZEROFILTER SHAPER PANNING SCALE MUL DIV ADD SUB CLIP MIX MULTIADD MONO ENVFOLLOWER LOGIC COMPARE SELECT EVENTSIGNAL '
    'PROCESS MIDISIGNAL DISTORTION CROSSMIX DELAY FBDELAY DCFILTER OSRAND REVERB EQ COMPEXP TRIGGER TRIGGERSEQ SAMPLEREC '
    'SAMPLER SVFILTER ABS NEG SQRT MIN MAX GLITCH SAPI COMBDELAY GMDLS BOWED FORMULA SNH WTFOSC FORMANT EQ3 OSCSYNC '
    'FOURIOZA'.split())}
IDS.update(CONSTANT=64, VOICE_FREQUENCY=65, VOICE_NOTE=66, VOICE_ATTACKVELOCITY=67, VOICE_TRIGGER=68, VOICE_GATE=69,
           VOICE_AFTERTOUCH=70)
# refs per node type (NodeMaxGUISignals; ADSR without trigger/gate) and whether a mode follows
REFS = dict(SYNTHROOT=2, CHANNELROOT=2, VOICEMANAGER=4, VOICEROOT=3, ADSR=5, LFO=4, OSCILLATOR=7, NOISEGEN=2, BQFILTER=4,
            ONEPOLEFILTER=2, ONEZEROFILTER=2, SHAPER=2, PANNING=2, MUL=2, DIV=2, ADD=2, SUB=2, CLIP=2, MIX=3, MONO=1,
            ENVFOLLOWER=3, EVENTSIGNAL=1, MIDISIGNAL=1, DISTORTION=3, DELAY=2, FBDELAY=5, COMBDELAY=2, DCFILTER=2, OSRAND=1,
            REVERB=6, COMPEXP=6, SVFILTER=3, ABS=1, NEG=1, SQRT=1, MIN=2, MAX=2, SNH=3,
            VOICE_FREQUENCY=1, VOICE_NOTE=1, VOICE_ATTACKVELOCITY=1, VOICE_TRIGGER=1, VOICE_GATE=1)
MODED = {'VOICEMANAGER', 'ADSR', 'LFO', 'OSCILLATOR', 'BQFILTER', 'MONO', 'MIDISIGNAL', 'DISTORTION', 'DELAY', 'FBDELAY',
         'COMBDELAY', 'SVFILTER', 'SNH'}
VARIADIC = {'NOTECONTROLLER', 'MULTIADD'}

# mode bits
SINE, SAW, PULSE, AATRISAW, AAPULSE = 0, 1, 2, 3, 4
VOICEFREQ, RANDPHASE = 0x800, 0x1000
LP, HP, BPQ, BPBW, NOTCH, AP, PEAK, LSHELF, HSHELF, RES, RESN = range(11)
NOTEMAP, QUADRATIC = 0x80, 0x40
OD, DAMP, QUANT, LIMIT, ASYM, DSIN = range(6)
D_BPM, D_SHORT, D_MIDDLE, D_LONG, D_NOTEMAP, D_NOTEMAP2 = range(6)
ADSR_EXP = 0x40
LFO_BIPOLAR, LFO_BPMSYNC = 0x200, 0x800


# ---- parameter mappings (from SynthNode.cpp) -----------------------------------------------------------------------------
def t_adsr(secs):
    """ADSR rate input for a stage of `secs` (rate = 1 / (x^3 * 418381.75 + 1) per sample)"""
    return (max(0.0, secs * SR - 1) / 418381.75) ** (1 / 3)


def f_map(hz):
    """filter frequency input (log map: f / 22050 = 2^((x - 1) * 10))"""
    return 1 + math.log2(max(hz, 1.0) / 22050.0) / 10


def q_map(q):
    """BQFILTER Q input (q = 2^(10 x))"""
    return math.log2(q) / 10


def db_in(db):
    """threshold / dB-gain inputs: dB = (x - 0.75) * 128"""
    return 0.75 + db / 128


def semis(s):
    """OSCILLATOR transpose / VOICEMANAGER transpose input"""
    return s / 128


def hz(f):
    """OSCILLATOR FREQ input for a fixed frequency (no VOICEFREQ): cycles/sample * 2"""
    return 2 * f / SR


def lfo_hz(f):
    """LFO FREQ input (non BPM-synced): cycles/sample = x^5 * 0.001"""
    return (f / SR / 0.001) ** 0.2


class Node:
    __slots__ = ('type', 'refs', 'mode', 'glob', 'off', 'name')

    def __init__(self, type_, refs, mode, glob, name=None):
        self.type, self.refs, self.mode, self.glob, self.name, self.off = type_, refs, mode, glob, name, None


class Const:
    __slots__ = ('v', 'off')

    def __init__(self, v):
        self.v, self.off = v, None


class Patch:
    def __init__(self):
        self.consts = {}
        self.nodes = []
        self.root = None
        self.chroot = [None] * 16
        self.nc = [[] for _ in range(16)]   # voicemanagers per channel

    # inputs: Node, Const, float (mono constant) or (l, r) tuple (stereo constant)
    def c(self, v):
        if isinstance(v, (Node, Const)): return v
        if isinstance(v, tuple) and v and v[0] in ('NC', 'CR'): return v   # notecontroller / channelroot placeholders (export)
        if isinstance(v, (int, float)): v = (float(v), float(v))
        key = tuple(struct.unpack('<f', struct.pack('<f', x))[0] for x in v)
        if key not in self.consts: self.consts[key] = Const(key)
        return self.consts[key]

    def n(self, type_, *refs, mode=None, voice=False, name=None):
        if type_ not in VARIADIC:
            assert len(refs) == REFS[type_], (type_, len(refs), REFS[type_])
            assert (mode is not None) == (type_ in MODED), (type_, mode)
        node = Node(type_, [self.c(r) for r in refs], mode, not voice, name)
        self.nodes.append(node)
        return node

    # ---- the frame: channels, voicemanagers -----------------------------------------------------------------------------
    def voicemanager(self, ch, voiceroot, lo=0, hi=127, poly=8, transpose=0.0):
        polybits = {64: 0, 32: 1, 16: 2, 8: 3}[poly] << 29
        vm = self.n('VOICEMANAGER', voiceroot, transpose, 0.0, 0.0, mode=lo | (hi << 8) | polybits)
        self.nc[ch].append(vm)
        return vm

    def channel(self, ch, chain, gain=1.0):
        """chain: the channel's global output (usually built on self.ncnode(ch))"""
        self.chroot[ch] = (chain, gain)

    def ncnode(self, ch):
        """placeholder for channel ch's notecontroller (sum of its voicemanagers); resolved at layout"""
        return ('NC', ch)

    # ---- layout and export ----------------------------------------------------------------------------------------------
    def build(self, master_in, master_gain=1.0):
        self.master = (master_in, master_gain)
        return self

    def _resolve(self):
        zero = self.c(0.0)
        ncs = [Node('NOTECONTROLLER', list(self.nc[ch]), None, True, 'nc%d' % ch) for ch in range(16)]

        crs = []

        def fix(x):
            if isinstance(x, tuple) and len(x) == 2 and x[0] == 'NC': return ncs[x[1]]
            if isinstance(x, tuple) and len(x) == 2 and x[0] == 'CR': return crs[x[1]]
            return x
        for ch in range(16):
            if self.chroot[ch] is None:
                crs.append(Node('CHANNELROOT', [zero, zero], None, True, 'cr%d' % ch))
            else:
                chain, g = self.chroot[ch]
                crs.append(Node('CHANNELROOT', [self.c(fix(chain)), self.c(g)], None, True, 'cr%d' % ch))
        for nd in self.nodes:
            nd.refs = [fix(r) for r in nd.refs]
        mi, mg = self.master
        root = Node('SYNTHROOT', [self.c(fix(mi)), self.c(mg)], None, True, 'root')
        return root, crs, ncs

    def export(self, path):
        root, crs, ncs = self._resolve()
        # keep only nodes reachable from the root (through refs)
        order = [root] + crs + ncs
        seen = set(id(x) for x in order)
        stack = list(order)
        reach = []
        while stack:
            x = stack.pop()
            for r in x.refs:
                if isinstance(r, Node) and id(r) not in seen:
                    seen.add(id(r)); reach.append(r); stack.append(r)
        rest = [nd for nd in self.nodes if id(nd) in seen and nd not in crs and nd not in ncs]
        nodes = order + rest
        off = 0
        for nd in nodes:
            nd.off = off
            off += 1 + len(nd.refs) + ((2 if nd.type == 'VOICEMANAGER' else 1) if nd.mode is not None else 0)
        assert crs[0].off == 3 and ncs[0].off == 3 + 16 * 3
        used = set(id(r) for nd in nodes for r in nd.refs if isinstance(r, Const))
        mono = sorted([k for k in self.consts.values() if id(k) in used and k.v[0] == k.v[1]], key=lambda k: k.v[0])
        stereo = sorted([k for k in self.consts.values() if id(k) in used and k.v[0] != k.v[1]], key=lambda k: k.v)
        c1 = off
        for k in mono: k.off = off; off += 2
        c2 = off
        for k in stereo: k.off = off; off += 4
        mx = off
        assert mx < 0x8000, mx
        words = []
        for nd in nodes:
            words.append(IDS[nd.type] | (len(nd.refs) << 8) | (int(nd.glob) << 15))
            words += [r.off for r in nd.refs]
            if nd.mode is not None:
                words.append(nd.mode & 0xffff)
                if nd.type == 'VOICEMANAGER': words.append((nd.mode >> 16) & 0xffff)
        for k in mono + stereo:
            for x in (k.v if k in stereo else k.v[:1]):
                b = struct.unpack('<I', struct.pack('<f', x))[0]
                words += [b & 0xffff, b >> 16]
        assert len(words) == mx
        types = {nd.type for nd in nodes}
        self.stats = dict(nodes=len(nodes), voice_nodes=sum(not nd.glob for nd in nodes), consts=len(mono) + len(stereo),
                          words=mx, types=sorted(types))
        with open(path, 'w') as f:
            f.write('// generated by wasm/tools/k64gen.py: do not edit\n')
            f.write('#ifndef _64K2PATCH_H_\n#define _64K2PATCH_H_\n#ifdef INCLUDE_NODES\n\n')
            f.write('static DWORD SynthMonoConstantOffset = %d;\nstatic DWORD SynthStereoConstantOffset = %d;\n'
                    'static DWORD SynthMaxOffset = %d;\n\nstatic WORD SynthNodes[] =\n{\n' % (c1, c2, mx))
            for nd in nodes:
                n = 1 + len(nd.refs) + ((2 if nd.type == 'VOICEMANAGER' else 1) if nd.mode is not None else 0)
                ws = words[nd.off:nd.off + n]
                f.write('\t%s, // 0x%04x %s%s%s\n' % (','.join('0x%04x' % w for w in ws), nd.off, nd.type,
                                                       '' if nd.glob else ' (voice)', ' ' + nd.name if nd.name else ''))
            for k in mono + stereo:
                n = 4 if k in stereo else 2
                f.write('\t%s, // 0x%04x %s\n' % (','.join('0x%04x' % w for w in words[k.off:k.off + n]), k.off,
                                                   ' '.join('%g' % x for x in (k.v if n == 4 else k.v[:1]))))
            f.write('};\n\n#endif // INCLUDE_NODES\n\n')
            for d in self.skips(nodes):
                f.write('#define %s\n' % d)
            f.write('\n#endif\n')
        return self.stats

    def skips(self, nodes):
        types = {nd.type for nd in nodes}
        out = []
        for t in IDS:
            # REVERB stays: in player mode VOICEMANAGER's init function is REVERB_init (it allocates the VMWork block), so a
            # player build with REVERB_SKIP does not link (upstream quirk)
            if IDS[t] >= 64 or t in ('SYNTHROOT', 'CHANNELROOT', 'NOTECONTROLLER', 'VOICEMANAGER', 'VOICEROOT', 'MUL', 'ADD',
                                     'REVERB'):
                continue
            if t not in types: out.append(t + '_SKIP')
        modes = lambda t: [nd.mode for nd in nodes if nd.type == t]
        out += ['ADSR_SKIP_TRIGGER_GATE', 'ADSR_SKIP_DBGAIN', 'VOICEMANAGER_ARP_SKIP', 'VOICEMANAGER_GLIDE_SKIP',
                'SPECIALDATA_SKIP', 'STOREDSAMPLES_SKIP', 'SONG_AFTERTOUCH_SKIP']
        if not any(m & ADSR_EXP for m in modes('ADSR')): out.append('ADSR_SKIP_EXP')
        waves = {m & 0xff for m in modes('OSCILLATOR') + modes('LFO')}
        for i, w in enumerate('SINE SAW PULSE AATRISAW AAPULSE AABITRISAW AABIPULSE RPSINE PNOISE AATRISAWSEQ SINESEQ'.split()):
            if i not in waves: out.append('WAVE_SKIP_' + w)
        bq = {m & 0xf for m in modes('BQFILTER')}
        for i, w in enumerate('LOWPASS HIGHPASS BANDPASS BANDPASSBW NOTCH ALLPASS PEAK LOWSHELF HIGHSHELF RESONANCE RESONANCENORM'.split()):
            if i not in bq: out.append('BQFILTER_SKIP_' + w)
        ds = {m & 0xffff for m in modes('DISTORTION')}
        for i, w in enumerate('OVERDRIVE DAMP QUANT LIMIT ASYM SIN'.split()):
            if i not in ds: out.append('DISTORTION_SKIP_' + w)
        dl = {m & 0xf for t in ('DELAY', 'FBDELAY', 'COMBDELAY') for m in modes(t)}
        for i, w in enumerate('BPMSYNC SHORT MIDDLE LONG NOTEMAP NOTEMAP2'.split()):
            if i not in dl: out.append('DELAY_SKIP_' + w)
        if not modes('DELAY') and not modes('FBDELAY'): out.append('DELAY_SKIP_ALLPASS')
        if not modes('COMBDELAY'): out.append('DELAY_SKIP_LINEAR')
        out.append('NOISEGEN_SKIP_BROWN')
        return out


# ---- song ---------------------------------------------------------------------------------------------------------------
class Song:
    def __init__(self, bpm, seconds, frame=16):
        self.bpm, self.frame = bpm, frame
        self.len = int(math.ceil(seconds * SR / frame)) * frame
        self.ev = {}   # (channel, type, cc) -> [(frame, value, value2)]

    def _f(self, t):
        return int(round(t * SR / self.frame))

    def note(self, ch, t, note, vel, dur):
        """note on at t (s) for dur (s); vel 1..127"""
        vel = max(1, min(127, int(round(vel))))
        self.ev.setdefault((ch, 1, 0), []).append((self._f(t), note, vel))
        self.ev.setdefault((ch, 0, 0), []).append((max(self._f(t + dur), self._f(t) + 1), note, 0))

    def on(self, ch, t, note, vel):
        self.ev.setdefault((ch, 1, 0), []).append((self._f(t), note, max(1, min(127, int(round(vel))))))

    def off(self, ch, t, note):
        self.ev.setdefault((ch, 0, 0), []).append((self._f(t), note, 0))

    def cc(self, ch, cc, t, value):
        assert 1 <= cc < 112
        self.ev.setdefault((ch, 3, cc), []).append((self._f(t), max(0, min(127, int(round(value)))), 0))

    def export(self, path):
        raw = bytearray()
        nev = 0
        # per channel: note offs, then note ons (an off and an on in the same frame: the off first), then ccs
        for key in sorted(self.ev, key=lambda k: (k[0], (0, 1, 3).index(k[1]), k[2])):
            ch, ty, cc = key
            evs = sorted(self.ev[key], key=lambda e: e[0])          # stable: same-frame order kept
            for i in range(0, len(evs), 65535):
                part = evs[i:i + 65535]
                n = len(part)
                raw += struct.pack('<I', n | (cc << 16) | (ty << 24) | (ch << 28))
                for sh in (0, 8, 16):
                    raw += bytes((e[0] >> sh) & 0xff for e in part)
                raw += bytes(e[1] for e in part)
                if ty == 1: raw += bytes(e[2] for e in part)
                nev += n
        enc = bytearray(len(raw))
        last = 0
        for i, b in enumerate(raw):
            enc[i] = (b - last) & 0xff
            last = b
        data = struct.pack('<fIII', float(self.bpm), self.len, self.frame, len(raw)) + bytes(enc) + b'\xff\xff\xff\xff'
        with open(path, 'w') as f:
            f.write('// generated by wasm/tools/k64gen.py: do not edit\n')
            f.write('#define SAMPLE_RATE 44100\n#define BPM %f\n#define MAX_SAMPLES %d\n\nstatic BYTE SynthStream[] =\n{\n'
                    % (self.bpm, self.len))
            for i in range(0, len(data), 32):
                f.write('\t' + ','.join('0x%02x' % b for b in data[i:i + 32]) + ',\n')
            f.write('};\n')
        self.stats = dict(events=nev, bytes=len(data), streams=len(self.ev))
        return self.stats
