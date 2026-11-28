"""Checks for make_archetype_map.add_to_profile: it edits a profile's "controls" block and must
never leave the file unparseable or change anything outside that block (audit B-12, 2026-11-28).

Run:  python tools/archetype/test_make_archetype_map.py
"""
import json, os, sys, tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from make_archetype_map import add_to_profile, strip_comments   # noqa: E402

NEW = {
    'amp preset': {'cc': 41, 'follows': 'style', 'type': 'select', 'positions': 4, 'low': 0, 'high': 1,
                   'once': True, 'picks': {'metal': [0.0, 0.5], 'default': [1.0]}},
    'amp input': {'cc': 42, 'follows': 'intensity', 'type': 'knob', 'low': 0.4, 'high': 0.6},
}
KEEP = '"output volume": { "cc": 7, "follows": "level", "type": "knob", "low": 0, "high": 1 }'
OLD_PRESET = '"amp preset": { "cc": 41, "follows": "style", "type": "select", "positions": 2, "picks": { "x": [0.5] } }'

CASES = {
    'plain': '{\n  "name": "t",\n  "controls": {\n    %s\n  },\n  "velocity_min": 70\n}\n' % KEEP,
    'trailing // comment (audit B)':
        '{\n  "name": "t",\n  "controls": {\n    %s\n    // the last line is a comment\n  },\n  "velocity_min": 70\n}\n' % KEEP,
    'replaced entry first (audit D)':
        '{\n  "name": "t",\n  "controls": {\n    %s,\n    %s\n  },\n  "velocity_min": 70\n}\n' % (OLD_PRESET, KEEP),
    'replaced entry last':
        '{\n  "name": "t",\n  "controls": {\n    %s,\n    %s\n  },\n  "velocity_min": 70\n}\n' % (KEEP, OLD_PRESET),
    'braces and quotes inside comments':
        '{\n  // "controls": { not this one }\n  "name": "t",\n  "controls": {\n    // a 12" cab { and a brace\n'
        '    %s,\n    /* block } comment " */\n    "other": { "cc": 9, "follows": "none" }\n  },\n  "velocity_min": 70\n}\n' % KEEP,
    'empty block': '{\n  "name": "t",\n  "controls": {},\n  "velocity_min": 70\n}\n',
    'empty block with a comment': '{\n  "name": "t",\n  "controls": {\n    // nothing yet\n  },\n  "velocity_min": 70\n}\n',
    'windows line endings': '{\r\n  "name": "t",\r\n  "controls": {\r\n    %s\r\n  },\r\n  "velocity_min": 70\r\n}\r\n' % KEEP,
    'controls is the last key': '{\n  "name": "t",\n  "controls": {\n    %s\n  }\n}\n' % KEEP,
}


def parse(text):
    return json.loads(strip_comments(text))


def main():
    failures = 0
    with tempfile.TemporaryDirectory() as d:
        for name, text in CASES.items():
            path = os.path.join(d, 'p.json')
            open(path, 'w', encoding='utf-8', newline='').write(text)
            before = parse(text)
            try:
                add_to_profile(path, NEW)
                once = open(path, encoding='utf-8', newline='').read()
                add_to_profile(path, NEW)               # a second run must change nothing
                twice = open(path, encoding='utf-8', newline='').read()
                after = parse(once)
                ok = (all(after['controls'].get(k) == v for k, v in NEW.items())
                      and {k: v for k, v in after.items() if k != 'controls'} == {k: v for k, v in before.items() if k != 'controls'}
                      and all(after['controls'].get(k) == v for k, v in before['controls'].items() if k not in NEW)
                      and once == twice
                      and os.path.exists(path + '.bak')
                      and open(path + '.bak', encoding='utf-8', newline='').read() == once)
                why = '' if ok else '  (result:\n' + once + ')'
            except SystemExit as e:
                ok, why = False, '  refused: %s' % e
            except Exception as e:                      # noqa: BLE001
                ok, why = False, '  %s: %s' % (type(e).__name__, e)
            print(('PASS  ' if ok else 'FAIL  ') + name + why)
            failures += 0 if ok else 1
            for ext in ('', '.bak', '.tmp'):
                try: os.remove(path + ext)
                except OSError: pass

        # a profile that would break must be refused and left exactly as it was
        bad = os.path.join(d, 'bad.json')
        text = '{\n  "controls": 5\n}\n'
        open(bad, 'w', encoding='utf-8', newline='').write(text)
        try:
            add_to_profile(bad, NEW)
            ok = False
        except SystemExit:
            ok = open(bad, encoding='utf-8', newline='').read() == text
        print(('PASS  ' if ok else 'FAIL  ') + 'a file it cannot edit safely is refused and left untouched')
        failures += 0 if ok else 1

        # the shipped profile
        shipped = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'profiles', 'power-riffer.json')
        copy = os.path.join(d, 'shipped.json')
        open(copy, 'w', encoding='utf-8', newline='').write(open(shipped, encoding='utf-8', newline='').read())
        try:
            add_to_profile(copy, NEW)
            first = open(copy, encoding='utf-8', newline='').read()
            add_to_profile(copy, NEW)
            ok = parse(first)['controls']['amp input'] == NEW['amp input'] and first == open(copy, encoding='utf-8', newline='').read()
        except SystemExit:
            ok = False
        print(('PASS  ' if ok else 'FAIL  ') + 'the shipped power-riffer.json takes the controls, twice, with no change the second time')
        failures += 0 if ok else 1

    print('\n%s' % ('ALL PASSED' if failures == 0 else '%d FAILED' % failures))
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
