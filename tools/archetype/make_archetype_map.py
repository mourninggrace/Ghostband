"""Ghostband x Neural DSP Archetype: Misha Mansoor X - the MIDI map and the controls.

Optional, for a rig that runs an Archetype amp sim after Power Riffer's DI
(2026-11-22, the owner's rig). Ghostband never requires it.

What it makes:
  1. Archetype's MIDI-mapping file (load it in Archetype: MIDI > menu > Open):
       CC 41 (CC Preset)   one routing per preset below; the CC VALUE picks it
       CC 42 (CC Absolute) Input Gain, -24..+24 dB across the CC
       CC 43 (CC Absolute) Output Gain, -24..+24 dB across the CC
  2. The two Ghostband controls that drive it, as a "controls" block for the
     guitar profile:
       "amp preset" - a select that follows the song's STYLE, sent ONCE at the
                      top of the song (a preset load is heavy; never mid-song)
       "amp input"  - a knob that follows INTENSITY, +-4 dB around 0, so loud
                      sections push the amp harder without touching anything
                      the preset set
       "amp output" - the chosen preset's OWN output level plus its trim in
                      TRIM_DB below ("paired" with "amp preset"), so presets
                      that come out louder than others can be evened out

Why presets and not one control per knob: Archetype has about 150 settings and
caps how many MIDI mappings it takes. One preset sets all of them, and its 423
factory presets carry Neural DSP's own style tags - the ones that suit a rhythm
guitar (about 85) are the candidates, by the song's style (see POOLS).

How a preset is named in a routing (verified on the owner's gig, 2026-11-28):
the target is JUCE String::hashCode64() of the preset file's FULL PATH.

Usage:  python make_archetype_map.py [--out FILE] [--profile PATH]
  --out      where to write the Archetype MIDI file
             (default Documents\\Ghostband\\Archetype\\Ghostband Archetype map.xml)
  --profile  a power-riffer.json to add the two controls to (its "controls"
             block is rewritten; every other byte is kept)
"""
import argparse, json, os, re, sys

PRESET_ROOT = r'C:\ProgramData\Neural DSP\Archetype Misha Mansoor X'
CHANNEL = 13          # guitar 1's channel; routings store it 0-based
CC_PRESET = 41
CC_INPUT = 42
CC_OUTPUT = 43
INPUT_DB = 4.0        # the input knob's swing either side of 0 dB

# WHICH PRESETS (2026-11-28, the owner: "ghostband picks roughly the same
# presets ... rather than all 4 hundred and some"). The first version used 20
# by hand. Now every preset that suits a rhythm guitar is a candidate, chosen
# from Neural DSP's own tags; each song's seed picks one from its style's pool,
# so songs differ and a reroll changes it. Of the 423 presets only about 85
# qualify - leads, cleans, ambient and pitched sounds, and any with a delay,
# reverb or modulation (it smears palm-muted chugs) are left out, except for
# blues and ballads. CC 41 carries up to 128 choices.
NOT_RHYTHM = {'Lead', 'Special FX', 'Atmospheric', 'Pitched', 'Electronic', 'Acoustic', 'DI',
              'Jazz', 'Country', 'Reggae', 'Funk & Soul'}

# Presets the owner has heard and ruled out, relative to PRESET_ROOT.
EXCLUDE = set()

# Ghostband style(s) -> a rule over a preset's tags / amp / effects.
POOLS = [
    ('metal,groove_metal,prog_metal,doom,sludge',
        lambda r: r['tags'] & {'Metal'} and r['tags'] & {'Rhythm', 'High-Gain'} and r['amp'] in ('1', '2')),
    ('thrash',
        lambda r: r['tags'] & {'Metal'} and r['tags'] & {'Tight'} and r['tags'] & {'Rhythm', 'High-Gain'} and r['amp'] in ('1', '2')),
    ('hard_rock',
        lambda r: r['tags'] & {'Rock & Hard Rock'} and r['tags'] & {'Crunch', 'Overdriven', 'Rhythm', 'Edge Of Breakup'}),
    ('alt_rock,emo,punk',
        lambda r: r['tags'] & {'Alternative'} and r['tags'] & {'Rhythm', 'Crunch', 'Overdriven'}),
    ('blues,ballad',
        lambda r: r['tags'] & {'Blues', 'Vintage', 'Edge Of Breakup', 'Crunch', 'Overdriven'} and not r['tags'] & {'High-Gain'}),
]
AMBIENT_OK = {'blues,ballad'}      # these pools may keep a delay / reverb / modulation
DEFAULT_POOL = 'hard_rock'         # a style with no pool of its own


def read_preset(path):
    """tags, selectedAmp and which effects are on, from a preset file (JUCE ValueTree in binary)."""
    b = open(path, 'rb').read()

    def cint(i):
        n = b[i]; i += 1
        neg = n & 0x80; n &= 0x7F
        v = int.from_bytes(b[i:i + n], 'little') if n else 0
        return (-v if neg else v), i + n

    def text(i):
        j = b.index(0, i)
        return b[i:j].decode('utf-8', 'replace'), j + 1

    props, taglist = {}, []

    def tree(i, under_tags=False):
        name, i = text(i)
        n, i = cint(i)
        local = {}
        for _ in range(n):
            k, i = text(i)
            size, i = cint(i)
            data = b[i:i + size] if size > 0 else b''
            i += max(size, 0)
            if data and data[0] == 5:
                local[k] = data[1:].rstrip(b'\0').decode('utf-8', 'replace')
        if name == 'tag' and 'value' in local:
            taglist.append(local['value'])
        for k, v in local.items():
            props.setdefault(k, v)
        kids, i = cint(i)
        for _ in range(kids):
            i = tree(i)
        return i

    tree(0)
    on = lambda k: props.get(k) == 'true'
    return {'tags': set(taglist), 'amp': props.get('selectedAmp', '0'),
            'bad_fx': on('glitchActive') or on('laserActive') or on('octaverActive') or on('preDelayActive'),
            'ambient': on('delayActive') or on('reverbActive') or on('modulationActive')}


def build_pools():
    """{style-key: [preset relative paths]} from the presets on disk, sorted, so the file is stable."""
    cache = {}
    for dp, dn, fn in os.walk(PRESET_ROOT):
        for f in sorted(fn):
            if not f.endswith('.xml'):
                continue
            full = os.path.join(dp, f)
            rel = os.path.relpath(full, PRESET_ROOT)
            if rel in EXCLUDE:
                continue
            try:
                cache[rel] = read_preset(full)
            except Exception:
                continue
    pools = {}
    for key, rule in POOLS:
        chosen = []
        for rel in sorted(cache):
            r = cache[rel]
            if not r['tags'] or r['tags'] & NOT_RHYTHM or r['bad_fx']:
                continue
            if r['ambient'] and key not in AMBIENT_OK:
                continue
            if rule(r):
                chosen.append(rel)
        pools[key] = chosen
    default = next(v for k, v in pools.items() if DEFAULT_POOL in k.split(','))
    pools['default'] = default
    return pools


# Per-preset level trim in dB, added to the preset's own output level. 0 = the
# preset exactly as its designer left it. Set by ear: louder presets negative.
TRIM_DB = {
}


def preset_output_db(path):
    """The preset's own Output Gain (dB), read from its file (a JUCE ValueTree in binary)."""
    import struct
    b = open(path, 'rb').read()

    def cint(i):
        n = b[i]; i += 1
        neg = n & 0x80; n &= 0x7F
        v = int.from_bytes(b[i:i + n], 'little') if n else 0
        return (-v if neg else v), i + n

    def text(i):
        j = b.index(0, i)
        return b[i:j].decode('utf-8', 'replace'), j + 1

    def tree(i):
        _, i = text(i)
        n, i = cint(i)
        found = None
        for _ in range(n):
            k, i = text(i)
            size, i = cint(i)
            data = b[i:i + size] if size > 0 else b''
            i += max(size, 0)
            if k == 'outputGain' and data:
                marker, body = data[0], data[1:]
                if marker == 5:
                    found = float(body.rstrip(b'\0').decode())
                elif marker == 4:
                    found = struct.unpack('<d', body[:8])[0]
                elif marker == 1:
                    found = float(struct.unpack('<i', body[:4])[0])
        kids, i = cint(i)
        for _ in range(kids):
            v, i = tree(i)
            if found is None and v is not None:
                found = v
        return found, i

    v, _ = tree(0)
    return 0.0 if v is None else v


def hash64(s):
    """JUCE String::hashCode64: result = 101 * result + codepoint, wrapping int64."""
    r = 0
    for ch in s:
        r = (101 * r + ord(ch)) & 0xFFFFFFFFFFFFFFFF
    return r - (1 << 64) if r >= 1 << 63 else r


def presets_in_order(pools):
    seen = []
    for lst in pools.values():
        for p in lst:
            if p not in seen:
                seen.append(p)
    return seen


def cc_value(k, n):
    # Exactly what Ghostband sends for position k of an n-position select.
    return min(127, max(0, int(k / (n - 1) * 127.0 + 0.5)))


def build():
    BY_STYLE = build_pools()
    for k, v in BY_STYLE.items():
        if not v:
            sys.exit('no presets qualified for ' + k)
    order = presets_in_order(BY_STYLE)
    n = len(order)
    if n > 128:
        sys.exit('%d presets - one CC carries at most 128' % n)
    missing = [p for p in order if not os.path.isfile(os.path.join(PRESET_ROOT, p))]
    if missing:
        sys.exit('missing presets:\n  ' + '\n  '.join(missing))
    values = [cc_value(k, n) for k in range(n)]
    if len(set(values)) != n:
        sys.exit('two presets would share a CC value - too many presets for one CC')

    routings = []
    for k, rel in enumerate(order):
        full = os.path.join(PRESET_ROOT, rel)
        routings.append('    <routing type="cc_preset" target="%d" midiChannel="%d" data1="%d"\n'
                        '             data2="%d" value="" enabled="1"/>'
                        % (hash64(full), CHANNEL - 1, CC_PRESET, values[k]))
    routings.append('    <routing type="cc_absolute" target="inputGain" midiChannel="%d" data1="%d"\n'
                    '             data2="127" value="0.0" enabled="1"/>' % (CHANNEL - 1, CC_INPUT))
    routings.append('    <routing type="cc_absolute" target="outputGain" midiChannel="%d" data1="%d"\n'
                    '             data2="127" value="0.0" enabled="1"/>' % (CHANNEL - 1, CC_OUTPUT))
    outputs = []
    for rel in order:
        db = preset_output_db(os.path.join(PRESET_ROOT, rel)) + TRIM_DB.get(rel, 0.0)
        outputs.append(round(min(1.0, max(0.0, (db + 24.0) / 48.0)), 6))
    xml = '<?xml version="1.0" encoding="UTF-8"?>\n\n<midi>\n  <routings>\n' + '\n'.join(routings) + '\n  </routings>\n</midi>\n'

    picks = {styles: [round(order.index(p) / (n - 1), 6) for p in lst] for styles, lst in BY_STYLE.items()}
    low = (24.0 - INPUT_DB) / 48.0
    high = (24.0 + INPUT_DB) / 48.0
    controls = {
        'amp preset': {'cc': CC_PRESET, 'follows': 'style', 'type': 'select', 'positions': n,
                       'low': 0, 'high': 1, 'once': True, 'picks': picks},
        'amp input':  {'cc': CC_INPUT, 'follows': 'intensity', 'type': 'knob',
                       'low': round(low, 6), 'high': round(high, 6)},
        'amp output': {'cc': CC_OUTPUT, 'follows': 'paired', 'type': 'knob', 'low': 0, 'high': 1,
                       'paired_with': 'amp preset', 'by_position': outputs},
    }
    table = [(k, values[k], rel, outputs[k] * 48.0 - 24.0) for k, rel in enumerate(order)]
    return xml, controls, table


def _scan(text):
    """Yield (index, char, in_code) for every character: in_code is False inside a
    string or a // or /* */ comment. A profile is JSON with comments (the loader
    allows them), and shipped ones have braces, quotes and commas inside comments."""
    i, n = 0, len(text)
    in_str = False
    while i < n:
        c = text[i]
        if in_str:
            yield i, c, False
            if c == '\\' and i + 1 < n:
                i += 1
                yield i, text[i], False
            elif c == '"':
                in_str = False
        elif c == '"':
            in_str = True
            yield i, c, False
        elif c == '/' and i + 1 < n and text[i + 1] == '/':
            while i < n and text[i] != '\n':
                yield i, text[i], False
                i += 1
            continue
        elif c == '/' and i + 1 < n and text[i + 1] == '*':
            end = text.find('*/', i + 2)
            end = n if end < 0 else end + 2
            while i < end:
                yield i, text[i], False
                i += 1
            continue
        else:
            yield i, c, True
        i += 1


def strip_comments(text):
    """The text with comments blanked out, so json.loads can check it."""
    keep = list(text)
    in_code_or_str = {}
    i, n = 0, len(text)
    in_str = False
    while i < n:
        c = text[i]
        if in_str:
            if c == '\\' and i + 1 < n:
                i += 2
                continue
            if c == '"':
                in_str = False
        elif c == '"':
            in_str = True
        elif c == '/' and i + 1 < n and text[i + 1] == '/':
            while i < n and text[i] != '\n':
                keep[i] = ' '
                i += 1
            continue
        elif c == '/' and i + 1 < n and text[i + 1] == '*':
            end = text.find('*/', i + 2)
            end = n if end < 0 else end + 2
            while i < end:
                if text[i] != '\n':
                    keep[i] = ' '
                i += 1
            continue
        i += 1
    return ''.join(keep)


def _find_controls(text):
    """(index of the '{' opening the top-level "controls" block, index of its closing '}')."""
    depth = 0
    pending = False          # saw "controls" and ':' - the next '{' opens it
    key_start = None
    start = None
    last_str = None
    cur = []
    for idx, c, code in _scan(text):
        if not code:
            if c == '"' and not cur:
                cur = ['']
                key_start = idx
            elif cur:
                if c == '"' and (idx > 0 and text[idx - 1] != '\\'):
                    last_str = (key_start, idx, text[key_start + 1:idx])
                    cur = []
            continue
        if cur:
            cur = []
        if c == '{' or c == '[':
            if pending and c == '{' and depth == 1:
                start = idx
                pending = False
            depth += 1
        elif c == '}' or c == ']':
            depth -= 1
            if start is not None and depth == 1 and c == '}':
                return start, idx
        elif c == ':' and depth == 1 and last_str and last_str[2] == 'controls':
            pending = True
    return None


def _entries(text, lo, hi):
    """The depth-1 entries between lo (just after the '{') and hi (the '}'):
    a list of (name, span_start, span_end) where the span runs from the entry's key
    through its value's closing brace."""
    out = []
    depth = 0
    key = None
    key_start = None
    in_key = False
    buf_start = None
    for idx, c, code in _scan(text[lo:hi]):
        idx += lo
        if depth == 0:
            if not code:
                if c == '"' and not in_key and key is None:
                    in_key, buf_start = True, idx
                elif c == '"' and in_key and text[idx - 1] != '\\':
                    key = text[buf_start + 1:idx]
                    key_start = buf_start
                    in_key = False
                continue
            if c == '{':
                depth = 1
        else:
            if not code:
                continue
            if c == '{' or c == '[':
                depth += 1
            elif c == '}' or c == ']':
                depth -= 1
                if depth == 0 and key is not None:
                    out.append((key, key_start, idx + 1))
                    key = None
    return out


def add_to_profile(path, controls):
    """Add (or replace) the controls in a profile's "controls" block; keep every other byte.

    Comment-aware (braces, quotes and commas inside // and /* */ comments are
    ignored), checks that the result still parses before touching the file, keeps
    the original as <file>.bak, and replaces the file in one step (audit B-12,
    2026-11-28: the old regex version could leave a profile unparseable - the
    plugin then falls back to generic chords with no strokes)."""
    text = open(path, encoding='utf-8', newline='').read()
    nl = '\r\n' if '\r\n' in text else '\n'
    found = _find_controls(text)
    if not found:
        sys.exit('no "controls" block in ' + path)
    lo, hi = found[0] + 1, found[1]

    # 1. drop the entries being replaced (and the comma that went with each)
    cut = [(a, b) for name, a, b in _entries(text, lo, hi) if name in controls]
    for a, b in sorted(cut, reverse=True):
        tail = b
        while tail < len(text) and text[tail] in ' \t\r\n':
            tail += 1
        if tail < len(text) and text[tail] == ',':
            b = tail + 1                          # a comma after it goes too
            while b < len(text) and text[b] in ' \t':
                b += 1
        else:
            head = a - 1                           # last entry: take the comma before it
            while head >= lo and text[head] in ' \t\r\n':
                head -= 1
            if head >= lo and text[head] == ',':
                a = head
        text = text[:a] + text[b:]
        hi -= (b - a)

    # 2. the last real character of the block, ignoring whitespace and comments
    last_real = None
    for idx, c, code in _scan(text[lo:hi]):
        if code and c not in ' \t\r\n':
            last_real = lo + idx
    additions = (',' + nl).join('    ' + json.dumps(name) + ': ' + json.dumps(spec) for name, spec in controls.items())
    if last_real is not None and text[last_real] != ',':
        text = text[:last_real + 1] + ',' + text[last_real + 1:]
        hi += 1
    # the new entries on their own lines before the closing brace, after anything
    # in the block (even a trailing comment); the whitespace the removal left is
    # trimmed first, so a second run writes exactly what the first did
    body_end = hi
    while body_end > lo and text[body_end - 1] in ' \t\r\n':
        body_end -= 1
    text = text[:body_end] + nl + additions + nl + '  ' + text[hi:]

    # 3. it must still parse, and carry exactly what was asked for
    try:
        doc = json.loads(strip_comments(text))
    except ValueError as e:
        sys.exit('refusing to write: the edited profile would not parse (%s). %s is untouched.' % (e, path))
    got = doc.get('controls', {})
    for name, spec in controls.items():
        if got.get(name) != spec:
            sys.exit('refusing to write: "%s" did not come out as intended. %s is untouched.' % (name, path))

    # 4. original kept, replacement in one step
    import shutil
    shutil.copyfile(path, path + '.bak')
    tmp = path + '.tmp'
    open(tmp, 'w', encoding='utf-8', newline='').write(text)
    os.replace(tmp, path)


if __name__ == '__main__':
    ap = argparse.ArgumentParser()
    ap.add_argument('--out', default=os.path.join(os.path.expanduser('~'), 'Documents', 'Ghostband', 'Archetype',
                                                  'Ghostband Archetype map.xml'))
    ap.add_argument('--profile')
    a = ap.parse_args()
    xml, controls, table = build()
    os.makedirs(os.path.dirname(a.out), exist_ok=True)
    open(a.out, 'w', encoding='utf-8', newline='\n').write(xml)
    print('Archetype MIDI map:', a.out, '(%d routings)' % (len(table) + 2))
    for k, v, rel, out_db in table:
        print('  CC%d = %3d  output %+6.2f dB  %s' % (CC_PRESET, v, out_db, rel))
    if a.profile:
        add_to_profile(a.profile, controls)
        print('controls added to', a.profile)
    else:
        print(json.dumps(controls, indent=1))
