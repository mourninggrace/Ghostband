#pragma once

#include "ghostband/Intent.h"

#include <string>
#include <vector>

namespace gb {

class MidiTrack;

// How one articulation is requested from a target plugin: a keyswitch note, a
// controller move, or both. Anything a profile does not define simply plays
// as a normal note, so an incomplete profile degrades instead of breaking.
struct ArticulationMapping
{
    bool defined     = false;
    bool hasKeyswitch = false;
    int  keyswitch    = 0;
    bool hasCC        = false;
    int  cc           = 0;
    int  ccValue      = 0;

    // Some keyswitches latch - a brief press changes a mode that stays changed -
    // and some are momentary, applying only while the key is held. MODO shows
    // which is which in a Latch column: its playing styles latch, its ghost,
    // hammer and force-slap switches do not. A momentary switch blipped before
    // the note has already been released by the time the note sounds, so it
    // does nothing whatsoever.
    bool hold         = false;
};

// One of the instrument's own knobs, and what the arrangement should make it
// follow. Any number of these can be declared - these instruments have far
// more controls than a fixed set of names could cover, so the profile names
// them and the generator drives whatever it finds.
struct ControlDef
{
    std::string name;
    int    cc      = -1;
    // intensity - tracks how loud the section is
    // lead      - up when this part leads, down when it supports
    // peaks     - on for choruses and solos, off in quiet sections
    // rising    - climbs across the song, for something that should build
    // paired    - the value listed for the position another select is on
    //             (see pairedWith / byPosition below)
    // muted     - on where this part plays PALM-MUTED, off everywhere else
    //             (2026-11-22). For a state that belongs to the chugs: a
    //             tightening pedal, a noise gate. Like "fixed" it is a state
    //             and not a level, so a supporting part is not held back on it.
    // fixed     - parked at `low`, and sent once per section
    // none      - never sent at all, leaving whatever the instrument is set
    //             to alone. "fixed" is not this: it actively drives the
    //             control to the bottom of its range.
    // level     - driven by the part's mix knob rather than by the
    //             arrangement. This is how a mix knob reaches an
    //             instrument's own volume: CC 7 is channel volume and most
    //             instrument plugins ignore it outright, which is why the
    //             mix knobs appeared to do nothing at all.
    //
    // Some controls have no right answer to tie to the arrangement - which
    // amp, which character, which pedal. They change the sound rather than
    // the dynamics, so the useful thing is to choose one:
    //
    // random      - a fresh choice every section, for something that can
    //               come and go, like a pedal kicking in for the chorus
    // random once - one choice held for the whole song, for something a
    //               band would not change mid-song, like the amp
    //
    // Both draw from a stream derived from the song seed, so the result is
    // reproducible and a reroll rerolls it.
    //
    // style       - one of the values listed for the SONG'S STYLE in `picks`,
    //               held for the whole song (2026-10-03). For sound choices
    //               that have right and wrong answers by genre - an amp, an
    //               effect, a room - taken from the instrument maker's own
    //               genre presets rather than rolled blind. A style with no
    //               list uses "default"; with neither, nothing is sent.
    std::string follows = "intensity";

    // For follows "style": per style (a key may name several, comma-separated,
    // e.g. "metal,thrash"; "default" for the rest), the values 0..1 to choose
    // from. In file order.
    std::vector<std::pair<std::string, std::vector<double>>> picks;

    // "knob"   sweeps continuously through its range.
    // "switch" lands on fully off or fully on, because a button has no
    //          meaningful middle and half a switch is not a thing an
    //          instrument can be.
    // "select" is a chooser with a fixed number of named positions - an amp
    //          model, a voicing, a mic. It picks one position and holds it
    //          for the whole section, because a selector that drifts
    //          between its choices mid-section is a fault, not a
    //          performance. Needs `positions` to know how many there are.
    std::string type = "knob";

    double low  = 0.0;      // value at the bottom of its range
    double high = 1.0;      // value at the top

    // How many choices a "select" offers. Ignored by the other types.
    // A selector's positions are evenly spread across the controller's
    // range, which is how a host maps a stepped parameter: position p of n
    // sits at p/(n-1), so the first is fully down and the last fully up.
    int positions = 0;

    // Sent ONCE, at the very start of the song, instead of at every section
    // (2026-11-22). For a control whose message does something heavy each
    // time it arrives - loading an amp sim's whole preset - where re-sending
    // the same value every section would reload it mid-song. Its value is the
    // first section's; with "style" or "random once" that is the song's value
    // anyway. A part with one of these holds its other first-beat controls
    // back by a beat, so they land after the load, not under it.
    bool once = false;

    // follows "paired" (2026-11-28): a value FOR EACH POSITION of another
    // control, a select that follows "style" - `pairedWith` names it,
    // `byPosition[p]` (0..1 of the controller) is what this one sends while
    // that one sits on position p. For a setting that belongs to a choice, not
    // to the song: an amp sim's output trim for whichever preset the song got.
    std::string pairedWith;
    std::vector<double> byPosition;

    bool isSwitch() const { return type == "switch"; }
    bool isSelect() const { return type == "select" && positions >= 2; }

    // The value this control sits at when `t` of its range is called for,
    // as 0..1 across the controller. Kept here rather than in the generator
    // so the plugin's list, the CLI and the renderer cannot disagree about
    // what a mapping actually does.
    double valueAt (double t) const;
};


// The controls one profile declares, and everything done with them. Held by
// What a control should probably follow, guessed from what it is called.
//
// Choosing between intensity, lead, level, random, random once, fixed and none
// asks the owner of a rig to already know how this engine thinks - and the
// first person to map eleven controls got most of them wrong, not through
// carelessness but because there was nothing to go on. A knob named "volume"
// has one sensible answer; so does one named "tune".
//
// A SUGGESTION, never a decision. It is applied when a control is first named
// and never again, so anything chosen by hand afterwards stands.
struct ControlSuggestion
{
    std::string follows = "intensity";
    std::string type    = "knob";
    double      low     = 0.0;
    double      high    = 1.0;
    int         positions = 0;

    // Why, in a few words, so the interface can say it out loud rather than
    // changing a field under someone and hoping they notice.
    std::string because;
};

ControlSuggestion suggestControl (const std::string& name);

// every profile type rather than only the phrase one: a drum kit and a bass
// have knobs worth reaching too, and the mix knobs need somewhere to land.
class ControlSet
{
public:
    bool any() const                                 { return ! defs.empty(); }
    const std::vector<ControlDef>& all() const       { return defs; }

    // Editable, because which knobs are worth automating is the owner's
    // decision and there is no sensible fixed list of them.
    std::vector<ControlDef>& editable()              { return defs; }

    int ccFor (const std::string& control) const;    // -1 when not mapped

    // The next CC not already spoken for, so a newly added control never
    // collides with one that has already been taught.
    int nextFreeCC() const;

    // Only the controls block, indented to sit inside a profile file. save()
    // splices this into the existing file rather than rewriting it, so a
    // profile's comments - which are the measured findings about the
    // instrument - survive being saved over.
    std::string toJson() const;

    // Emits the CC moves an arrangement asked for. Controls the arrangement
    // must not touch - "none" and "level" - are dropped here, which is the one
    // place a controller message actually gets written.
    void render (const std::vector<ControlIntent>& intents, int channel,
                 int leadTicks, MidiTrack& track) const;

    // True when some control is taught to follow the part's mix knob.
    bool hasLevelControl() const;

private:
    std::vector<ControlDef> defs;
};

// Splices a controls block into an existing profile file, leaving every other
// byte alone. Shared by all three profile types.
bool saveControlsInto (const std::string& path, const ControlSet& controls,
                       std::string& error);

// Replaces one named block in a profile file, leaving every other byte alone.
// `block` is the whole replacement including the key.
bool spliceProfileBlock (const std::string& path, const std::string& key,
                         const std::string& block, std::string& error);

// Reads one named block back out, including the key, in the exact form
// spliceProfileBlock would write. False if the file has no such block.
//
// This is what lets an install merge rather than clobber: the four blocks the
// plugin ever writes back - a taught control map, a calibrated drum map, a bass
// range and a chord zone - can be lifted out of the copy already installed and
// carried into the incoming one.
bool extractProfileBlock (const std::string& path, const std::string& key,
                          std::string& block);

// Reads a set of taught controls out of JSON text of the form ControlSet::toJson
// writes - `"controls": { ... }` - so the same mappings can live somewhere other
// than inside a profile file. False if there is no controls block in it.
bool parseControlsJson (const std::string& text, ControlSet& out);

class DrumProfile
{
public:
    DrumProfile();

    std::string name = "Generic GM drums";
    std::string id   = "gm";

    // Which real plugin this profile drives, as opposed to which profile it is.
    //
    // Seven files describe the same SSD5 - Terry Date, Classic, Deluxe 1 and 2,
    // Designer and the rest - and they are all one plugin in one rack with one
    // set of MIDI Learn assignments. Taught control mappings belong to that
    // plugin, not to whichever file happens to be loaded, so they are stored
    // against this rather than against `id`. Falls back to `id` when a profile
    // does not say, which is what every profile written before this did.
    std::string instrument;

    // False when this instrument's volume cannot be reached from outside at all.
    //
    // SSD5 exposes exactly one named parameter, Bypass, and 2080 anonymous
    // "MIDI CC n|m" slots; its own Map page will not assign a volume CC, and it
    // does not implement CC 7. So no control here can follow "level", CC 7 is
    // not a fallback, and a mix knob for it is a knob that does nothing - which
    // this project has repeatedly found to be worse than no knob at all.
    //
    // The plugin hides that part's mix knob when this is false. Use a gain block
    // in the host instead. Default true: an instrument is assumed reachable
    // until somebody establishes otherwise.
    bool volumeReachable = true;


    int  channel     = 10;
    int  velocityMin = 25;
    int  velocityMax = 127;
    int  hitTicks    = 30;      // note length for one-shots

    // True when the mapping is derived rather than confirmed against the real
    // plugin. The CLI reports this so an unverified map is never mistaken for
    // a tested one.
    bool        needsVerification = false;
    std::string verificationNote;

    // Returns -1 when this kit has no such voice, letting the generator
    // substitute rather than emit a note that triggers the wrong sample.
    int noteFor (DrumVoice v) const;

    bool hasVoice (DrumVoice v) const { return noteFor (v) >= 0; }

    // A kit has knobs too - room, overheads, bleed - and its volume is reached
    // the same way every other instrument's is.
    ControlSet  controls;
    std::string sourcePath;

    bool save (const std::string& path, std::string& error) const
    {
        return saveControlsInto (path, controls, error);
    }

    static bool load (const std::string& path, DrumProfile& out, std::string& error);

    void render (const std::vector<DrumIntent>& intents, MidiTrack& track) const;

private:
    // depth guards against a profile that inherits from itself.
    static bool loadImpl (const std::string& path, DrumProfile& out,
                          std::string& error, int depth);

    std::vector<int> noteMap;
};

class BassProfile
{
public:
    BassProfile();

    std::string name = "Generic bass";
    std::string id   = "generic_bass";

    // Which real plugin this profile drives, as opposed to which profile it is.
    //
    // Seven files describe the same SSD5 - Terry Date, Classic, Deluxe 1 and 2,
    // Designer and the rest - and they are all one plugin in one rack with one
    // set of MIDI Learn assignments. Taught control mappings belong to that
    // plugin, not to whichever file happens to be loaded, so they are stored
    // against this rather than against `id`. Falls back to `id` when a profile
    // does not say, which is what every profile written before this did.
    std::string instrument;

    // False when this instrument's volume cannot be reached from outside at all.
    //
    // SSD5 exposes exactly one named parameter, Bypass, and 2080 anonymous
    // "MIDI CC n|m" slots; its own Map page will not assign a volume CC, and it
    // does not implement CC 7. So no control here can follow "level", CC 7 is
    // not a fallback, and a mix knob for it is a knob that does nothing - which
    // this project has repeatedly found to be worse than no knob at all.
    //
    // The plugin hides that part's mix knob when this is false. Use a gain block
    // in the host instead. Default true: an instrument is assumed reachable
    // until somebody establishes otherwise.
    bool volumeReachable = true;


    int  channel     = 1;
    int  velocityMin = 30;
    int  velocityMax = 127;
    int  highestNote = 67;

    // Keyswitches must arrive before the note they modify, never on the same
    // tick, or a plugin can apply them one note late.
    int keyswitchLeadTicks = 30;
    int keyswitchVelocity  = 100;

    bool        needsVerification = false;
    std::string verificationNote;

    // A range can be confirmed by ear long before anybody works out what this
    // instrument's keyswitches mean, and a guessed keyswitch can silence it
    // outright - so the two are tracked separately and articulations are only
    // sent once somebody has actually checked them.
    bool articulationsVerified = false;

    int lowestNoteFor (const std::string& tuning) const;

    // For writing a calibrated range back to the profile file.
    const std::vector<std::pair<std::string, int>>& allLowestNotes() const
    {
        return lowestByTuning;
    }

    void setLowestNoteFor (const std::string& tuning, int note);

    ArticulationMapping articulation (BassArtic a) const;

    ControlSet  controls;
    std::string sourcePath;

    bool save (const std::string& path, std::string& error) const
    {
        return saveControlsInto (path, controls, error);
    }

    static bool load (const std::string& path, BassProfile& out, std::string& error);

    void render (const std::vector<BassIntent>& intents,
                 MidiTrack& track,
                 const std::string& tuning) const;

private:
    std::vector<std::pair<std::string, int>> lowestByTuning;
    std::vector<ArticulationMapping> artics;
};

// Driver for a phrase-driven instrument: the UJAM family and anything else that
// wants a chord held in one key zone and a phrase selected from another. The
// engine never names a key here - it says "muted" or "open" and this decides
// what that means for one specific plugin.
class PhraseProfile
{
public:
    PhraseProfile();

    std::string name = "Generic phrase instrument";
    std::string id   = "generic_phrase";

    // Which real plugin this profile drives, as opposed to which profile it is.
    //
    // Seven files describe the same SSD5 - Terry Date, Classic, Deluxe 1 and 2,
    // Designer and the rest - and they are all one plugin in one rack with one
    // set of MIDI Learn assignments. Taught control mappings belong to that
    // plugin, not to whichever file happens to be loaded, so they are stored
    // against this rather than against `id`. Falls back to `id` when a profile
    // does not say, which is what every profile written before this did.
    std::string instrument;

    // False when this instrument's volume cannot be reached from outside at all.
    //
    // SSD5 exposes exactly one named parameter, Bypass, and 2080 anonymous
    // "MIDI CC n|m" slots; its own Map page will not assign a volume CC, and it
    // does not implement CC 7. So no control here can follow "level", CC 7 is
    // not a fallback, and a mix knob for it is a knob that does nothing - which
    // this project has repeatedly found to be worse than no knob at all.
    //
    // The plugin hides that part's mix knob when this is false. Use a gain block
    // in the host instead. Default true: an instrument is assumed reachable
    // until somebody establishes otherwise.
    bool volumeReachable = true;


    int  channel     = 2;
    int  velocityMin = 60;
    int  velocityMax = 127;

    // Two kinds of target live behind this one class.
    //
    // Phrase-driven (UJAM guitars): hold a chord in a low key zone, press a key
    // in a phrase zone, and the instrument performs the riff. Ghostband states
    // the harmony and picks the phrase; the rhythm belongs to the instrument.
    //
    // Note-driven (an ordinary piano): there is no phrase to pick, so Ghostband
    // has to supply the rhythm itself by emitting chords repeatedly. The feel
    // then decides how often, rather than which phrase key to press.
    bool phraseDriven = true;

    bool isPhraseDriven() const { return phraseDriven; }

    // STROKE-driven ("mode": "strokes", 2026-10-09 - Splash Sound Power Riffer
    // and Guitar Strum): the chord is a HELD key that frets it, and every strum
    // is one key press - down, up, palm-muted, a dead hit - that rings until the
    // next stroke or a STOP key. Ghostband still writes the rhythm, so this is
    // not phrase-driven; it just speaks it as fretting-hand and picking-hand
    // keys instead of as the chord's notes. Such an instrument plays no single
    // notes, so guitar 1 keeps strumming where it would harmonise a twin line.
    bool strokeMode = false;
    int  strokeChordKey[12] = { -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1 };   // by root pitch class
    // Chord-type keys, for an instrument that has them (Guitar Strum): major,
    // minor, dominant 7th, sus4, sus2, diminished, power. -1 = none; a power-
    // chord-only instrument (Power Riffer) leaves them all unset.
    int  strokeTypeKey[7] = { -1, -1, -1, -1, -1, -1, -1 };
    int  strokeDown = -1, strokeUp = -1, strokePalm = -1, strokeHitDown = -1, strokeHitUp = -1, strokeStop = -1;
    int  strokeChordLeadTicks = 12;   // the chord is fretted this far ahead of the stroke
    int  strokeStopGapTicks   = 60;   // a rest at least this long after a strum is stopped, not left ringing
    // PATTERN-driven ("mode": "patterns", 2026-10-09 - NI Session Guitarist
    // Electric Sunburst): the instrument plays its own recorded strum, arpeggio
    // and riff patterns, in time with the HOST, for as long as a chord is held
    // in its chord range. Ghostband holds each harmony once (never overlapping
    // the next - its chord detection reads an overlap as two chords), picks the
    // pattern slot by the section's feel, sets how hard it plays through pitch
    // bend (its "Impact" slider; velocity is ignored), and plays an ending key
    // before a break. Index of patternSlotKey is the PhraseFeel.
    bool patternMode = false;
    int  patternSlotKey[8] = { -1, -1, -1, -1, -1, -1, -1, -1 };
    int  patternEndingKey  = -1;    // the ending played before a break
    int  patternLeadTicks  = 60;    // chords and slots change this far early (the manual asks for it)
    int  patternBreakTicks = 480;   // a gap at least this long gets the ending and a release
    double patternImpactLow = -0.6, patternImpactHigh = 0.6;   // pitch bend at accent 0 and 1, -1..1
    bool canPlayLines() const { return ! strokeMode && ! patternMode; }
    // The "strokes" block as it reads in a profile, for Calibrate to write back.
    std::string strokesJson() const;
    std::string patternsJson() const;

    // Where chords are voiced. Roots are folded into this range.
    int  chordLowest  = 24;
    int  chordHighest = 47;


    // Phrase keys are momentary: a short blip switches the active phrase, and
    // it must land before the chord it applies to.
    int  phraseLeadTicks   = 60;
    int  phraseBlipTicks   = 40;
    int  phraseVelocity    = 100;

    // Strum spread: how far apart the notes of one chord are struck. A real
    // guitarist never sounds a chord's notes simultaneously, and simultaneous
    // notes are most of why a generated guitar part sounds like a keyboard.
    // Zero for a piano, where the notes genuinely do land together.
    int  strumTicks = 0;

    // Articulation keyswitches, for an instrument that plays notes.
    //
    // A phrase-driven instrument's keyswitch IS the performance: you hold it and
    // it plays a riff. A notes instrument's keyswitch only chooses HOW the notes
    // it is sent will sound - palm muted, staccato, a power chord, tremolo - and
    // is tapped rather than held, because it latches. Same `phrases` block in
    // the file, because the thing being chosen is still the section's feel;
    // completely different emission.
    //
    // Off unless the profile says the numbers have been checked. A guessed
    // keyswitch is the one mistake in this project that has silenced a whole
    // song, so the same discipline the bass articulations use applies here: the
    // notes go out and the switches do not, until somebody has confirmed them.
    bool keyswitchesVerified = false;

    // Vibrato, on the notes a phrase lands on.
    //
    // The other half of the gesture the bend starts: a guitarist slides up into
    // a note and then shakes it, and a held note with no vibrato is the single
    // most obvious tell that nobody is holding the instrument.
    //
    // Sent as a controller rather than a keyswitch, so like the bend the worst
    // case is that nothing happens - which is why it can be declared before it
    // has been heard. Shreddage takes it on the modwheel by default; anything
    // that does not is simply unaffected.
    //
    // Off unless a profile names the controller.
    int vibratoCC     = -1;
    int vibratoDepth  = 90;    // how far the controller is pushed, 0-127
    int vibratoTicks  = 160;   // how long it takes to come in

    // Bends, and whether this instrument has any.
    //
    // Off unless a profile says otherwise, and deliberately so. Pitch bend is a
    // channel message: it moves everything sounding on the channel, and one left
    // off centre leaves the whole part out of tune until something resets it. An
    // instrument that ignores bend loses nothing by never being sent one, and an
    // instrument that honours it must not be sent one until somebody has heard
    // that it does.
    //
    // `bendRangeSemitones` is the instrument's own wheel range, not a choice -
    // getting it wrong puts the bend short or sharp of the note it is aiming at.
    // Two semitones is the near-universal default.
    bool   canBend            = false;
    double bendRangeSemitones = 2.0;

    // How far a bend reaches for, and how long it takes to arrive. A whole tone
    // over about a sixteenth is the ordinary rock bend.
    double bendSemitones      = 2.0;
    int    bendTicks          = 90;

    // How far one lead note runs into the next, in ticks. Zero means they do not
    // touch, which is what every instrument here needed until now.
    //
    // Some libraries key their legato off exactly that overlap: a new note taken
    // while the previous one is still sounding is hammered on or pulled off
    // rather than picked, with no keyswitch involved. Shreddage does, and it is
    // the difference between a fast line and a fluid one. Ghostband could not
    // produce a legato note at all before this, because the lead renderer cut
    // every note to end precisely where the next began.
    //
    // Only ever a few ticks. This is a trigger, not a musical overlap - too much
    // and a monophonic instrument starts stealing its own voices.
    int legatoOverlapTicks = 0;

    // How far apart two notes can be and still be hammered on or pulled off.
    //
    // Shreddage's manual is explicit: the hammer/pull range defaults to two
    // semitones, and a wider interval simply will not trigger one. Overlapping
    // a leap therefore buys nothing and costs something - on a monophonic
    // instrument it is one more chance to steal a voice.
    //
    // It also matters musically. A player hammers within a position and picks
    // when the hand moves, so overlapping everything is not just useless at the
    // leaps, it is wrong at them. And a line where every note is a hammer-on
    // fades: Shreddage scales legato volume down until a non-legato note is
    // struck, so a run with no picked notes in it quietly disappears.
    int legatoMaxLeapSemitones = 2;

    // Controls are declared per profile; see gb::ControlSet.
    using ControlDef = gb::ControlDef;

    ControlSet controls;

    // Kept as thin forwards so every existing call site still reads the same.
    int  ccFor (const std::string& c) const        { return controls.ccFor (c); }
    bool hasControls() const                       { return controls.any(); }
    const std::vector<ControlDef>& allControls() const { return controls.all(); }
    std::vector<ControlDef>& editableControls()    { return controls.editable(); }
    int  nextFreeCC() const                        { return controls.nextFreeCC(); }
    std::string controlsJson() const               { return controls.toJson(); }

    // Writes the profile back in the format load() reads, so a mapping made in
    // the plugin survives and travels with the profile.
    std::string toJson() const;

    bool save (const std::string& path, std::string& error) const;

    std::string sourcePath;   // where this was loaded from, for saving back

    bool        needsVerification = false;
    std::string verificationNote;

    // How an instrument is told which articulation to use.
    //
    // Two mechanisms, because instruments offer two. A KEYSWITCH is a note
    // outside the playable range; a CC is a controller value. They are declared
    // in the same "phrases" block, exactly as bass articulations already are:
    //
    //   "muted": 13                     a keyswitch on note 13
    //   "muted": { "cc": 40, "value": 20 }   the same thing on a controller
    //
    // The CC form is the safer of the two and worth preferring wherever an
    // instrument offers it. A controller nothing has learned does nothing at
    // all; a note aimed at the wrong instrument gets PLAYED, which is how a
    // guitar once received another guitar's articulation switches and treated
    // them as music.
    struct PhraseSwitch
    {
        int note  = -1;   // -1 when this feel is not mapped by note
        int cc    = -1;   // -1 when this feel is not mapped by controller
        int value = 0;    // the controller value that selects it

        bool mapped()   const { return note >= 0 || cc >= 0; }
        bool byControl() const { return cc >= 0; }
    };

    PhraseSwitch switchFor (PhraseFeel f) const;

    // A RAKE ON THIS INSTRUMENT IS A VELOCITY, not a switch: Shreddage layers a
    // muted scrape before any Sustain note played at 120-127 (manual,
    // Articulations). 0 = no rake. The generator asks with LeadArtic::Rake.
    int rakeVelocity = 0;

    // Send the keyswitch beside a CC as well as the CC (2026-09-27, Hydra).
    // On the owner's map Sustain is a CC 40 band AND (once he adds the rule) a
    // latching key; only one latching key is ever held, so pressing Sustain's
    // releases a Staccato or Mute left latched - which the CC alone never did.
    // Off for everything else: there the keyswitch is only a record.
    bool keyswitchWithControl = false;

    // A RAKE THAT LEADS INTO ITS NOTE (2026-09-27). Where Rake is its own
    // articulation (the owner's map: a CC 40 band), playing a note on it is a
    // scrape and nothing else - "hit a note for a second and then went quiet".
    // So the rake is played as a short note of its own just before, and the
    // note itself on the section's articulation.
    bool rakeAsPrelude = false;

    // A REAL SLIDE INTO A NOTE: the key that holds Legato Slide (non-latching;
    // C0 = 24 on the owner's map). A scoop is then a short note two semitones
    // below, run into the target with this key held - a recorded slide rather
    // than a pitch-wheel nudge nobody could hear. -1: scoop with the wheel.
    int  slideKeyswitch = -1;

    // The other FX keys and the picking-mode keys (manual pp17, 35: fixed
    // keys, not part of the articulation map). -1: the instrument has none.
    int  fretNoiseKey = -1, slideNoteKey = -1, thrashNoteKey = -1;
    int  pickUpKey = -1, pickDownKey = -1, pickAlternateKey = -1, pickEconomyKey = -1;

    // The per-note gestures, declared the same way as the section feels above
    // and selected by the same mechanism - because on this instrument they ARE
    // the same mechanism. Shreddage has one active articulation at a time,
    // whether it is "palm muted for this verse" or "pinch harmonic on this one
    // note", so both live on one selector.
    //
    // That is what makes a per-note gesture cost three messages rather than
    // one: select it, play the note, put the section's own articulation back.
    // See restoreAfterArtic.
    PhraseSwitch switchFor (LeadArtic a) const;
    bool hasLeadArtic (LeadArtic a) const { return switchFor (a).mapped(); }

    // -1 when this instrument has no key for that feel, in which case the
    // generator's choice is quietly ignored rather than triggering the wrong one.
    // Notes only - a feel mapped to a controller reports -1 here, because there
    // is no note to press and callers that want one are asking about notes.
    int keyFor (PhraseFeel f) const;
    bool hasFeel (PhraseFeel f) const { return switchFor (f).mapped(); }

    static bool load (const std::string& path, PhraseProfile& out, std::string& error);

    void render (const PhrasePart& part, MidiTrack& track) const;

    // Every phrase key this profile defines, lowest first, for calibration.
    std::vector<std::pair<PhraseFeel, int>> allPhraseKeys() const;

    // -1 removes it. Public so a keyswitch map can be built without a file -
    // the harness needs one, and calibration will want to write one.
    void setKeyFor (PhraseFeel f, int note);

    // Is this note a SWITCH rather than music?
    //
    // Public because the question is asked from outside: anything checking
    // "did this instrument play something it cannot play" has to tell the two
    // apart. A keyswitch sits outside the playable range deliberately - that is
    // what stops it being heard - so a range check that cannot separate them
    // reports every keyswitch as a fault, which is the right answer to the
    // wrong question.
    bool isSwitchNote (int note) const { return switchKind (note) != SwitchKind::None; }

    // WHAT KIND of switch, for anything that has to SHOW one.
    //
    // A keyswitch drawn as a note is a lie the grid tells: `A7` in the GTR 2
    // column looks like a guitar playing a note two octaves above anything it
    // owns. It is not music, it is an instruction on the same wire, and the
    // only reason it looked like music is that nothing asked it what it was.
    //
    // Which one it is matters as much as that it is one, because they answer
    // different questions - how a note sounds, where on the neck it is played,
    // where the hand is - and the hand switch carries its fret in the VELOCITY,
    // so it is the one case where the number beside a switch means something.
    enum class SwitchKind { None = 0, Feel, Neck, Hand, Artic };

    SwitchKind switchKind (int note) const
    {
        // The keyswitch recorded beside a controller counts too: it is sent to
        // put the section's articulation back after a keyswitched gesture.
        for (const PhraseSwitch& s : phraseKeys)
            if (s.note >= 0 && s.note == note) return SwitchKind::Feel;
        for (const PhraseSwitch& s : frettingKeys)
            if (! s.byControl() && s.note == note) return SwitchKind::Neck;
        for (const PhraseSwitch& s : leadArtics)
            if (! s.byControl() && s.note == note) return SwitchKind::Artic;

        // The hand-position note is a switch like any other, and it would
        // otherwise be reported as a note the instrument cannot play.
        if (handKeyswitch >= 0 && note == handKeyswitch) return SwitchKind::Hand;

        // And the key held for a slide into a note.
        if (slideKeyswitch >= 0 && note == slideKeyswitch) return SwitchKind::Artic;
        for (int k : { fretNoiseKey, slideNoteKey, thrashNoteKey,
                       pickUpKey, pickDownKey, pickAlternateKey, pickEconomyKey })
            if (k >= 0 && note == k) return SwitchKind::Artic;

        return SwitchKind::None;
    }

private:
    std::vector<PhraseSwitch> phraseKeys;

    // HOW THE INSTRUMENT SHOULD CHOOSE ITS STRINGS AND FRETS, per feel.
    //
    // A second switch alongside the articulation, and a genuinely different
    // question: the articulation is how a note SOUNDS, this is where on the
    // neck it is played. Shreddage samples every pitch on several strings and
    // they do not sound the same, so a lead line placed by a "play the chord"
    // algorithm is voiced wrong even when every note is right.
    //
    // Its own map because a feel needs both - a solo wants Sustain AND the
    // fretting mode that gives a three-octave reach at one hand position, and
    // there is nowhere in `phrases` to say the second thing.
    //
    // Empty on any profile that does not declare one, which is every profile
    // but Hydra, and nothing is sent.
    std::vector<PhraseSwitch> frettingKeys;

    // WHERE THE HAND SITS, per feel, as a fret number.
    //
    // Shreddage's "Set Hand" keyswitch is unusual and rather elegant: one note,
    // and the VELOCITY is the fret. Manual p28 - "the hand position selected
    // equals the velocity of the keyswitch note (velocity 1 = fret position 1,
    // velocity 2 = position 2)". So this is not a PhraseSwitch like the others;
    // it is one note plus a number per feel.
    //
    // 0 means do not send. Velocity 0 would be a note-off anyway, so fret 1 is
    // the lowest thing that can be asked for, which is also the lowest fret.
    int handKeyswitch = -1;
    std::vector<int> handFrets;

    PhraseSwitch frettingFor (PhraseFeel f) const
    {
        const size_t i = static_cast<size_t> (f);
        return i < frettingKeys.size() ? frettingKeys[i] : PhraseSwitch();
    }   // indexed by PhraseFeel
    std::vector<PhraseSwitch> leadArtics;   // indexed by LeadArtic
};

} // namespace gb
