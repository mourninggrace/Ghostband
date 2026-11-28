#include "ghostband/Profile.h"
#include "ghostband/Groove.h"
#include "ghostband/Json.h"
#include "ghostband/MidiFile.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <fstream>
#include <vector>

namespace gb {

//==============================================================================
// Intent vocabulary. These names are the contract between the generators and
// every profile JSON file, so they must stay stable once profiles exist in the
// wild.

static const char* kDrumVoiceNames[] =
{
    "kick", "snare", "sidestick", "rimshot",
    "hat_closed", "hat_open", "hat_pedal",
    "ride", "ride_bell",
    "crash", "crash2", "china", "splash",
    "tom1", "tom2", "tom3", "tom4"
};

const char* drumVoiceName (DrumVoice v)
{
    const size_t i = static_cast<size_t> (v);
    return i < static_cast<size_t> (DrumVoice::Count) ? kDrumVoiceNames[i] : "kick";
}

DrumVoice drumVoiceFromName (const std::string& s, bool& ok)
{
    for (size_t i = 0; i < static_cast<size_t> (DrumVoice::Count); ++i)
    {
        if (s == kDrumVoiceNames[i])
        {
            ok = true;
            return static_cast<DrumVoice> (i);
        }
    }
    ok = false;
    return DrumVoice::Kick;
}

static const char* kPhraseFeelNames[] =
{
    "silent", "sparse", "muted", "driving", "open", "busy", "solo", "fills"
};

static const size_t kNumPhraseFeels = sizeof (kPhraseFeelNames) / sizeof (kPhraseFeelNames[0]);

const char* phraseFeelName (PhraseFeel f)
{
    const size_t i = static_cast<size_t> (f);
    return i < kNumPhraseFeels ? kPhraseFeelNames[i] : "driving";
}

PhraseFeel phraseFeelFromName (const std::string& s, bool& ok)
{
    for (size_t i = 0; i < kNumPhraseFeels; ++i)
    {
        if (s == kPhraseFeelNames[i])
        {
            ok = true;
            return static_cast<PhraseFeel> (i);
        }
    }
    ok = false;
    return PhraseFeel::Driving;
}

static const char* kLeadArticNames[] =
{
    "normal", "rake", "pinch", "choke", "harmonic", "tap",
    "mute", "staccato", "tremolo"
};

static const size_t kNumLeadArtics = sizeof (kLeadArticNames) / sizeof (kLeadArticNames[0]);

const char* leadArticName (LeadArtic a)
{
    const size_t i = static_cast<size_t> (a);
    return i < kNumLeadArtics ? kLeadArticNames[i] : "normal";
}

LeadArtic leadArticFromName (const std::string& s, bool& ok)
{
    for (size_t i = 0; i < kNumLeadArtics; ++i)
    {
        if (s == kLeadArticNames[i])
        {
            ok = true;
            return static_cast<LeadArtic> (i);
        }
    }
    ok = false;
    return LeadArtic::Normal;
}

static const char* kBassArticNames[] =
{
    "normal", "palm_mute", "dead", "slide", "hammer", "slap", "pop"
};

static const size_t kNumBassArtics = sizeof (kBassArticNames) / sizeof (kBassArticNames[0]);

const char* bassArticName (BassArtic a)
{
    const size_t i = static_cast<size_t> (a);
    return i < kNumBassArtics ? kBassArticNames[i] : "normal";
}

BassArtic bassArticFromName (const std::string& s, bool& ok)
{
    for (size_t i = 0; i < kNumBassArtics; ++i)
    {
        if (s == kBassArticNames[i])
        {
            ok = true;
            return static_cast<BassArtic> (i);
        }
    }
    ok = false;
    return BassArtic::Normal;
}

//==============================================================================

static int clampInt (int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

// Either the short form, "drive": 22, or the full one:
//   "drive": { "cc": 22, "follows": "intensity", "low": 0.2, "high": 0.9 }
//
// Shared by every profile type, because a drum kit's knobs are declared exactly
// the way a guitar's are.
static void loadControls (const Json& j, ControlSet& out)
{
    const Json& controls = j["controls"];
    if (! controls.isObject())
        return;

    for (const std::string& key : controls.keys())
    {
        const Json& def = controls[key];
        ControlDef c;
        c.name = key;

        if (def.isObject())
        {
            c.cc        = clampInt (def.intOr ("cc", -1), -1, 127);
            c.follows   = def.stringOr ("follows", "intensity");
            c.type      = def.stringOr ("type", "knob");
            c.low       = def.numberOr ("low", 0.0);
            c.high      = def.numberOr ("high", 1.0);
            c.positions = clampInt (def.intOr ("positions", 0), 0, 128);
            c.once      = def.boolOr ("once", false);
            c.pairedWith = def.stringOr ("paired_with", "");
            const Json& byPos = def["by_position"];
            if (byPos.isArray())
                for (size_t k = 0; k < byPos.size(); ++k)
                    c.byPosition.push_back (std::clamp (byPos[k].asNumber (0.0), 0.0, 1.0));

            const Json& picks = def["picks"];
            if (picks.isObject())
                for (const std::string& styles : picks.keys())
                {
                    const Json& list = picks[styles];
                    std::vector<double> values;
                    if (list.isArray())
                        for (size_t k = 0; k < list.size(); ++k)
                            values.push_back (std::clamp (list[k].asNumber (0.0), 0.0, 1.0));
                    if (! values.empty())
                        c.picks.emplace_back (styles, values);
                }
        }
        else
        {
            c.cc = clampInt (def.asInt (-1), -1, 127);
        }

        if (c.cc >= 0)
            out.editable().push_back (c);
    }
}

static int velocityFor (double accent, int lo, int hi)
{
    if (accent < 0.0) accent = 0.0;
    if (accent > 1.0) accent = 1.0;
    return clampInt (lo + static_cast<int> (accent * (hi - lo) + 0.5), 1, 127);
}

//==============================================================================

DrumProfile::DrumProfile()
    : noteMap (static_cast<size_t> (DrumVoice::Count), -1)
{
    // General MIDI defaults. Most drum libraries ship a GM-compatible mode, so
    // an unknown plugin makes broadly correct sounds before anyone writes it a
    // profile of its own.
    noteMap[static_cast<size_t> (DrumVoice::Kick)]      = 36;
    noteMap[static_cast<size_t> (DrumVoice::Snare)]     = 38;
    noteMap[static_cast<size_t> (DrumVoice::SideStick)] = 37;
    noteMap[static_cast<size_t> (DrumVoice::Rimshot)]   = 40;
    noteMap[static_cast<size_t> (DrumVoice::HatClosed)] = 42;
    noteMap[static_cast<size_t> (DrumVoice::HatPedal)]  = 44;
    noteMap[static_cast<size_t> (DrumVoice::HatOpen)]   = 46;
    noteMap[static_cast<size_t> (DrumVoice::Ride)]      = 51;
    noteMap[static_cast<size_t> (DrumVoice::RideBell)]  = 53;
    noteMap[static_cast<size_t> (DrumVoice::Crash)]     = 49;
    noteMap[static_cast<size_t> (DrumVoice::Crash2)]    = 57;
    noteMap[static_cast<size_t> (DrumVoice::China)]     = 52;
    noteMap[static_cast<size_t> (DrumVoice::Splash)]    = 55;
    noteMap[static_cast<size_t> (DrumVoice::Tom1)]      = 48;
    noteMap[static_cast<size_t> (DrumVoice::Tom2)]      = 47;
    noteMap[static_cast<size_t> (DrumVoice::Tom3)]      = 45;
    noteMap[static_cast<size_t> (DrumVoice::Tom4)]      = 43;
}

int DrumProfile::noteFor (DrumVoice v) const
{
    const size_t i = static_cast<size_t> (v);
    return i < noteMap.size() ? noteMap[i] : -1;
}

// Directory portion of a path, including the trailing separator.
static std::string directoryOf (const std::string& path)
{
    const size_t slash = path.find_last_of ("/\\");
    return slash == std::string::npos ? std::string() : path.substr (0, slash + 1);
}

bool DrumProfile::loadImpl (const std::string& path, DrumProfile& out,
                            std::string& error, int depth)
{
    if (depth > 8)
    {
        error = path + ": profile inheritance is nested too deeply (a cycle?)";
        return false;
    }

    Json j;
    if (! Json::parseFile (path, j, error))
        return false;

    if (! j.isObject())
    {
        error = path + ": top level must be a JSON object";
        return false;
    }

    // A kit variant states only what differs from its base. The five SSD5 kits
    // share one map and differ mostly in which pieces exist, so each variant is
    // a handful of lines rather than a copy of the whole thing.
    if (j.has ("inherits"))
    {
        const std::string parent = directoryOf (path) + j["inherits"].asString();
        if (! loadImpl (parent, out, error, depth + 1))
        {
            error = path + ": while loading inherited profile: " + error;
            return false;
        }
    }
    else
    {
        out = DrumProfile();
    }

    out.name              = j.stringOr ("name", out.name);
    out.id                = j.stringOr ("id", out.id);
    out.instrument        = j.stringOr ("instrument", "");
    out.volumeReachable   = j.boolOr ("volume_reachable", true);
    out.channel           = clampInt (j.intOr ("channel", out.channel), 1, 16);
    out.velocityMin       = clampInt (j.intOr ("velocity_min", out.velocityMin), 1, 127);
    out.velocityMax       = clampInt (j.intOr ("velocity_max", out.velocityMax), 1, 127);
    out.hitTicks          = std::max (1, j.intOr ("hit_ticks", out.hitTicks));
    out.needsVerification = j.boolOr ("needs_verification", false);
    out.verificationNote  = j.stringOr ("verification_note", "");

    if (out.velocityMax < out.velocityMin)
        std::swap (out.velocityMin, out.velocityMax);

    loadControls (j, out.controls);
    out.sourcePath = path;

    const Json& notes = j["notes"];
    if (notes.isObject())
    {
        for (const std::string& key : notes.keys())
        {
            bool ok = false;
            const DrumVoice v = drumVoiceFromName (key, ok);
            if (! ok)
            {
                error = path + ": unknown drum voice \"" + key + "\"";
                return false;
            }

            const Json& value = notes[key];

            // null means "this kit does not have that voice", which is different
            // from omitting the key (keep the inherited default).
            out.noteMap[static_cast<size_t> (v)] =
                value.isNull() ? -1 : clampInt (value.asInt (-1), -1, 127);
        }
    }

    return true;
}

bool DrumProfile::load (const std::string& path, DrumProfile& out, std::string& error)
{
    return loadImpl (path, out, error, 0);
}

void DrumProfile::render (const std::vector<DrumIntent>& intents, MidiTrack& track) const
{
    for (const DrumIntent& d : intents)
    {
        const int note = noteFor (d.voice);
        if (note < 0)
            continue;   // kit has no such piece; the generator already chose a fallback

        const int vel = velocityFor (d.accent, velocityMin, velocityMax);
        track.addNoteOn  (d.tick, channel, note, vel);
        track.addNoteOff (d.tick + hitTicks, channel, note);
    }
}

//==============================================================================

BassProfile::BassProfile()
    : artics (kNumBassArtics)
{
    lowestByTuning = { { "standard", 28 }, { "drop_d", 26 }, { "drop_c", 24 }, { "b_standard", 23 } };
}

void BassProfile::setLowestNoteFor (const std::string& tuning, int note)
{
    for (auto& kv : lowestByTuning)
        if (kv.first == tuning) { kv.second = note; return; }

    lowestByTuning.emplace_back (tuning, note);
}

int BassProfile::lowestNoteFor (const std::string& tuning) const
{
    for (const auto& kv : lowestByTuning)
        if (kv.first == tuning) return kv.second;

    // Unknown tuning: assume standard rather than guessing a lower one, so we
    // never write notes below what the instrument can actually play.
    for (const auto& kv : lowestByTuning)
        if (kv.first == "standard") return kv.second;

    return 28;
}

ArticulationMapping BassProfile::articulation (BassArtic a) const
{
    const size_t i = static_cast<size_t> (a);
    return i < artics.size() ? artics[i] : ArticulationMapping();
}

bool BassProfile::load (const std::string& path, BassProfile& out, std::string& error)
{
    Json j;
    if (! Json::parseFile (path, j, error))
        return false;

    if (! j.isObject())
    {
        error = path + ": top level must be a JSON object";
        return false;
    }

    out = BassProfile();

    out.name               = j.stringOr ("name", out.name);
    out.id                 = j.stringOr ("id", out.id);
    out.instrument        = j.stringOr ("instrument", "");
    out.volumeReachable   = j.boolOr ("volume_reachable", true);
    out.channel            = clampInt (j.intOr ("channel", out.channel), 1, 16);
    out.velocityMin        = clampInt (j.intOr ("velocity_min", out.velocityMin), 1, 127);
    out.velocityMax        = clampInt (j.intOr ("velocity_max", out.velocityMax), 1, 127);
    out.highestNote        = clampInt (j.intOr ("highest_note", out.highestNote), 0, 127);
    out.keyswitchLeadTicks = std::max (1, j.intOr ("keyswitch_lead_ticks", out.keyswitchLeadTicks));
    out.keyswitchVelocity  = clampInt (j.intOr ("keyswitch_velocity", out.keyswitchVelocity), 1, 127);
    out.needsVerification  = j.boolOr ("needs_verification", false);
    out.sourcePath            = path;
    // Separate from the note map: a range can be confirmed by ear while the
    // articulation map is still a guess, and a guessed keyswitch can silence
    // an instrument outright.
    out.articulationsVerified = j.boolOr ("articulations_verified", false);
    out.verificationNote   = j.stringOr ("verification_note", "");

    if (out.velocityMax < out.velocityMin)
        std::swap (out.velocityMin, out.velocityMax);

    const Json& low = j["lowest_note"];
    if (low.isObject())
    {
        out.lowestByTuning.clear();
        for (const std::string& key : low.keys())
            out.lowestByTuning.emplace_back (key, clampInt (low[key].asInt (28), 0, 127));
    }

    // The bass never read its own controls block.
    //
    // The drum and phrase loaders both do; this one did not, so every mapping
    // taught on a bass sat in the file and was never loaded back. That includes
    // the one mapped to follow "level", which is what the bass mix knob reaches
    // - without it the knob falls back to CC 7, and MODO, like most instrument
    // plugins, does not implement CC 7. The mapping was correct on disk the
    // whole time and nothing ever picked it up.
    loadControls (j, out.controls);

    const Json& arts = j["articulations"];
    if (arts.isObject())
    {
        for (const std::string& key : arts.keys())
        {
            bool ok = false;
            const BassArtic a = bassArticFromName (key, ok);
            if (! ok)
            {
                error = path + ": unknown bass articulation \"" + key + "\"";
                return false;
            }

            const Json& def = arts[key];
            ArticulationMapping m;
            m.defined = true;

            if (def.has ("keyswitch"))
            {
                m.hasKeyswitch = true;
                m.keyswitch    = clampInt (def.intOr ("keyswitch", 0), 0, 127);
            }
            if (def.has ("cc"))
            {
                m.hasCC   = true;
                m.cc      = clampInt (def.intOr ("cc", 1), 0, 127);
                m.ccValue = clampInt (def.intOr ("value", 0), 0, 127);
            }

            m.hold = def.boolOr ("hold", false);

            out.artics[static_cast<size_t> (a)] = m;
        }
    }

    return true;
}

PhraseProfile::PhraseProfile()
    : phraseKeys (kNumPhraseFeels),  // every feel unmapped: no note, no controller
      frettingKeys (kNumPhraseFeels),
      handFrets (kNumPhraseFeels, 0),
      leadArtics (kNumLeadArtics)
{
    // The default is a plain pitched instrument, voicing chords in a middle
    // register. That is the safe fallback for an unknown target: pressing a
    // guessed phrase key triggers the wrong riff, whereas a chord in a normal
    // range just plays the chord. A file that wants phrase mode says so.
    phraseDriven = false;
    chordLowest  = 48;
    chordHighest = 72;
}

//==============================================================================
// What a control should probably follow, from what it is called.
//
// Every rule here is a claim about instruments rather than about this engine,
// which is why it lives in the engine's own file and not in the interface: the
// CLI and any future tool should guess the same way.
//
// Ordered most specific first. "master volume" must not match the "master"
// rule before the "volume" one, and "pitch bend range" must not be read as a
// bend to perform rather than a range to leave alone.
ControlSuggestion suggestControl (const std::string& name)
{
    std::string n;
    for (char c : name)
        n += static_cast<char> (std::tolower (static_cast<unsigned char> (c)));

    // Whole words, not substrings.
    //
    // Plain find() reads "dynamics" as containing "mic" and "model" as
    // containing "mod", so a dynamics knob was suggested a microphone's
    // treatment and an amp model was suggested a modulation effect. Short
    // words are the useful ones here - amp, cab, mic, mod, tune - and they are
    // exactly the ones that hide inside longer ones.
    //
    // A boundary is anything that is not a letter, so "anti-repetition" still
    // matches "repetition" and "pitch bend range" still matches "bend range".
    const auto has = [&n] (const char* word)
    {
        const std::string w (word);
        size_t from = 0;

        while (true)
        {
            const size_t at = n.find (w, from);
            if (at == std::string::npos) return false;

            const bool startOk = (at == 0)
                || ! std::isalpha (static_cast<unsigned char> (n[at - 1]));

            const size_t after = at + w.size();
            const bool endOk = (after >= n.size())
                || ! std::isalpha (static_cast<unsigned char> (n[after]));

            if (startOk && endOk) return true;
            from = at + 1;
        }
    };

    ControlSuggestion s;

    // ---- settings: one correct value, nothing to express ----
    //
    // "none" rather than "fixed" throughout. Fixed would hold them actively,
    // which costs a controller message per section on a wire where a knob
    // sitting in MIDI Learn takes the first thing it hears. That is not
    // hypothetical - it is how a pitch bend range learned a mix knob's CC.
    if (has ("bend range") || has ("pitch bend") || has ("tune") || has ("tuning")
        || has ("transpose") || has ("octave") || has ("capo"))
    {
        s.follows = "none";
        s.because = "a setting with one correct value, so Ghostband leaves it alone";
        return s;
    }

    if (has ("midi") || has ("channel") || has ("invert") || has ("latency")
        || has ("velocity curve") || has ("round robin") || has ("repetition")
        || has ("polyphon") || has ("mono mode") || has ("input"))
    {
        s.follows = "none";
        s.type    = has ("mode") || has ("invert") ? "switch" : s.type;
        s.because = "configuration rather than performance - set it by hand once";
        return s;
    }

    // ---- the mix knob's target ----
    if (has ("volume") || has ("level") || has ("output") || has ("master"))
    {
        s.follows = "level";
        s.because = "this is what the part's mix knob should reach";
        return s;
    }

    // ---- brightness and voice: up when the part is out front ----
    if (has ("tone") || has ("bite") || has ("presence") || has ("bright")
        || has ("treble") || has ("cut") || has ("air"))
    {
        s.follows = "lead";
        s.low     = 0.2;
        s.high    = 0.85;
        s.because = "brighter when this part is leading, darker when supporting";
        return s;
    }

    if (has ("pickup") || has ("signal") || has ("position"))
    {
        s.follows   = "lead";
        s.type      = "select";
        s.positions = 3;
        s.because   = "neck behind somebody, bridge out front, as a player would";
        return s;
    }

    // ---- a choice with no right answer, held for the song ----
    if (has ("amp") || has ("cab") || has ("model") || has ("character")
        || has ("voicing") || has ("mic") || has ("kit") || has ("preset")
        || has ("selection") || has ("style"))
    {
        s.follows   = "random once";
        s.type      = "select";
        s.positions = 4;
        s.because   = "a choice a band makes once and keeps for the whole song";
        return s;
    }

    // ---- colour that can come and go ----
    if (has ("reverb") || has ("ambience") || has ("delay") || has ("room")
        || has ("width") || has ("focus") || has ("finisher") || has ("effect")
        || has ("chorus") || has ("mod"))
    {
        s.follows = "random";
        s.because = "colour, free to change between sections";
        return s;
    }

    // ---- how hard it is being played ----
    //
    // AFTER colour, deliberately. "amount" and "depth" are generic modifiers
    // that describe how much of the thing named beside them, so they have to
    // yield to that noun: "ambience amount" is ambience, not intensity, and
    // matching on "amount" first made it exactly that mistake.
    if (has ("drive") || has ("gain") || has ("distort") || has ("dynamic")
        || has ("attack") || has ("intensity") || has ("depth") || has ("amount"))
    {
        s.follows = "intensity";
        s.low     = 0.25;
        s.high    = 0.9;
        s.because = "follows how hard the section is played";
        return s;
    }

    // ---- a soloist's gesture ----
    if (has ("vibrato") || has ("unison") || has ("slide") || has ("harmonic")
        || has ("tap") || has ("whammy") || has ("wah"))
    {
        s.follows = "lead";
        s.low     = 0.0;
        s.high    = 0.45;
        s.because = "a lead player's gesture, so it belongs to whoever is out front";
        return s;
    }

    // Anything ending in "mode" or reading like a toggle is a switch, and a
    // switch nobody has explained is safest left alone.
    if (has ("mode") || has ("enable") || has ("bypass") || has ("on/off")
        || has ("toggle") || has ("mute"))
    {
        s.follows = "none";
        s.type    = "switch";
        s.because = "a toggle with no obvious right answer, so nothing sends it";
        return s;
    }

    s.because = "no rule matched the name, so this is the plain default";
    return s;
}

double ControlDef::valueAt (double t) const
{
    const auto clamp01 = [] (double v) { return v < 0.0 ? 0.0 : (v > 1.0 ? 1.0 : v); };
    t = clamp01 (t);

    if (isSelect())
    {
        // A selector's declared range is in positions, not in a continuous
        // sweep: low and high say which of its choices this song is allowed to
        // use, and t picks one of those. Rounding to a position is the whole
        // point - landing between two choices would select neither.
        const int last = positions - 1;
        const auto toPos = [last, &clamp01] (double v)
        {
            const int p = static_cast<int> (clamp01 (v) * last + 0.5);
            return p < 0 ? 0 : (p > last ? last : p);
        };

        const int lo = toPos (low);
        const int hi = toPos (high);
        int p = lo + static_cast<int> (t * (hi - lo) + (hi >= lo ? 0.5 : -0.5));
        p = p < 0 ? 0 : (p > last ? last : p);

        return static_cast<double> (p) / static_cast<double> (last);
    }

    const double v = clamp01 (low + t * (high - low));

    // A switch still honours its declared range, which is what lets a control
    // be parked on: "follows": "fixed" with "low": 1 holds it down for the
    // whole song. Thresholding an unscaled t would have made that impossible.
    if (isSwitch())
        return v > 0.5 ? 1.0 : 0.0;

    return v;
}

int ControlSet::ccFor (const std::string& control) const
{
    for (const ControlDef& c : defs)
        if (c.name == control) return c.cc;
    return -1;
}

bool ControlSet::hasLevelControl() const
{
    for (const ControlDef& c : defs)
        if (c.follows == "level" && c.cc >= 0) return true;
    return false;
}

// Emits the controller moves an arrangement asked for.
//
// Both exclusions live here rather than only in the generator, because this is
// the one place a controller message is actually written and a guard anywhere
// else can be walked around. "none" means leave the instrument alone; "level"
// belongs to the part's mix knob, and letting the arrangement drive it too
// would have the two fighting over one controller.
void ControlSet::render (const std::vector<ControlIntent>& intents, int channel,
                         int leadTicks, MidiTrack& track) const
{
    const auto defFor = [this] (const ControlIntent& c) -> const ControlDef*
    {
        for (const ControlDef& d : defs)
            if (d.name == c.control) return &d;
        return nullptr;
    };
    const auto sendable = [] (const ControlDef* def, const ControlIntent& c)
    {
        return def != nullptr && def->cc >= 0
            && ! ((def->follows == "none" && ! c.pinned) || def->follows == "level");
    };
    const auto valueOf = [] (const ControlIntent& c)
    {
        return clampInt (static_cast<int> (c.amount * 127.0 + 0.5), 0, 127);
    };

    // The "once" controls first, at the top of the song, each a single time -
    // first, so in the same tick they arrive ahead of everything else.
    std::vector<const ControlDef*> sentOnce;
    for (const ControlIntent& c : intents)
    {
        const ControlDef* def = defFor (c);
        if (! sendable (def, c) || ! def->once) continue;
        if (std::find (sentOnce.begin(), sentOnce.end(), def) != sentOnce.end()) continue;
        sentOnce.push_back (def);
        track.addCC (0, channel, def->cc, valueOf (c));
    }

    // Then the rest, as they always were - except that with a "once" control
    // in the part, nothing else goes out in the song's first beat, so the load
    // it triggers is not racing the controls meant to sit on top of it.
    const int settle = sentOnce.empty() ? 0 : kPPQ;
    for (const ControlIntent& c : intents)
    {
        const ControlDef* def = defFor (c);
        if (! sendable (def, c) || def->once) continue;
        track.addCC (std::max (settle, c.tick - leadTicks), channel, def->cc, valueOf (c));
    }
}

int ControlSet::nextFreeCC() const
{
    for (int cc = 22; cc <= 119; ++cc)
    {
        bool taken = false;
        for (const ControlDef& c : defs)
            if (c.cc == cc) { taken = true; break; }

        // Skip the controllers that already mean something universally, so a
        // mapping never fights channel volume or the sustain pedal.
        if (cc == 64 || cc == 7 || cc == 1 || cc == 11 || cc == 10)
            continue;

        if (! taken) return cc;
    }
    return -1;
}

std::string PhraseProfile::toJson() const
{
    auto q = [] (const std::string& s) { return "\"" + s + "\""; };
    auto num = [] (double v) { return formatNumber (v); };   // exact and locale-free - see Json.h

    std::string j = "{\n";
    j += "  // Written by Ghostband. Control mappings were made in the plugin.\n\n";
    j += "  \"name\": " + q (name) + ",\n";
    j += "  \"id\": "   + q (id)   + ",\n";
    j += "  \"channel\": " + std::to_string (channel) + ",\n\n";
    j += "  \"mode\": " + q (phraseDriven ? "phrase" : "notes") + ",\n\n";
    j += "  \"needs_verification\": " + std::string (needsVerification ? "true" : "false") + ",\n";
    if (! verificationNote.empty())
        j += "  \"verification_note\": " + q (verificationNote) + ",\n";
    j += "\n";
    j += "  \"chord_zone\": { \"lowest_note\": " + std::to_string (chordLowest)
       + ", \"highest_note\": " + std::to_string (chordHighest) + " },\n\n";
    j += "  \"velocity_min\": " + std::to_string (velocityMin) + ",\n";
    j += "  \"velocity_max\": " + std::to_string (velocityMax) + ",\n";
    j += "  \"strum_ticks\": "  + std::to_string (strumTicks) + ",\n";

    if (keyswitchesVerified)
        j += "  \"keyswitches_verified\": true,\n";

    if (legatoOverlapTicks > 0)
        j += "  \"legato\": { \"overlap_ticks\": "
           + std::to_string (legatoOverlapTicks)
           + ", \"max_leap_semitones\": " + std::to_string (legatoMaxLeapSemitones)
           + " },\n";

    if (canBend)
        j += "  \"bend\": { \"range_semitones\": " + num (bendRangeSemitones)
           + ", \"reach_semitones\": " + num (bendSemitones)
           + ", \"ticks\": " + std::to_string (bendTicks) + " },\n";

    // NOT gated on phraseDriven, which it used to be.
    //
    // A phrase instrument's keyswitch IS the performance, so it was assumed
    // only those had one. A notes instrument's keyswitch chooses how its notes
    // will sound - a different mechanism added later - and Shreddage is exactly
    // that: notes mode, with six articulations. Writing this file out in full
    // would have dropped every one of them.
    //
    // It has never happened, because save() splices the controls block into the
    // existing file and only falls back to a full rewrite when there is no
    // controls block to splice - and Shreddage has one. So this was a live
    // trapdoor with a rug over it, found by a test profile that had no controls
    // and therefore took the fallback.
    if (! phraseKeys.empty())
    {
        j += "  \"phrase_lead_ticks\": " + std::to_string (phraseLeadTicks) + ",\n";
        j += "  \"phrase_blip_ticks\": " + std::to_string (phraseBlipTicks) + ",\n";
        j += "  \"phrase_velocity\": "   + std::to_string (phraseVelocity) + ",\n";

        std::string ph;
        for (size_t i = 0; i < phraseKeys.size(); ++i)
        {
            const PhraseSwitch& sw = phraseKeys[i];
            if (! sw.mapped())
                continue;

            std::string value;

            if (sw.byControl())
            {
                value = "{ \"cc\": " + std::to_string (sw.cc)
                      + ", \"value\": " + std::to_string (sw.value);

                // The keyswitch is written back when the profile carries one,
                // because it was measured off the instrument and is worth not
                // having to find twice. It is a record, not an instruction -
                // the cc is what gets sent.
                if (sw.note >= 0)
                    value += ", \"keyswitch\": " + std::to_string (sw.note);

                value += " }";
            }
            else
            {
                value = std::to_string (sw.note);
            }

            ph += (ph.empty() ? "" : ",\n") + std::string ("    ")
                + q (phraseFeelName (static_cast<PhraseFeel> (i))) + ": " + value;
        }
        if (! ph.empty())
            j += "\n  \"phrases\": {\n" + ph + "\n  },\n";
    }

    j += "\n  " + controlsJson() + "\n}\n";
    return j;
}

// A JSON string, with the characters that would end it early made safe.
//
// A control's name is typed by hand in the Settings screen, and this is what
// writes it back into the profile. Without escaping, one double quote in a name
// produced a file that was no longer JSON - and the next load then failed, fell
// back to the generic profile, and the instrument lost its note range, its
// keyswitches, its bends and everything else measured about it. Two characters
// on a keyboard, and an evening of calibration gone.
static std::string jsonString (const std::string& s)
{
    std::string out = "\"";
    for (const char raw : s)
    {
        const unsigned char c = static_cast<unsigned char> (raw);
        switch (c)
        {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b";  break;
            case '\f': out += "\\f";  break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:
                if (c < 0x20)
                {
                    char esc[8];
                    std::snprintf (esc, sizeof (esc), "\\u%04x", c);
                    out += esc;
                }
                else
                {
                    // Bytes above 0x7f are left alone: profiles are UTF-8 and a
                    // multi-byte character passes through unharmed as long as
                    // it is not taken apart.
                    out += raw;
                }
                break;
        }
    }
    return out + "\"";
}

// Just the controls block, indented to sit inside a profile file.
std::string ControlSet::toJson() const
{
    auto q = [] (const std::string& s) { return jsonString (s); };
    auto num = [] (double v) { return formatNumber (v); };   // exact and locale-free - see Json.h

    std::string ctl;
    for (const ControlDef& c : defs)
        ctl += (ctl.empty() ? "" : ",\n") + std::string ("    ") + q (c.name)
             + ": { \"cc\": " + std::to_string (c.cc)
             + ", \"follows\": " + q (c.follows)
             + ", \"type\": " + q (c.type)
             + (c.positions >= 2 ? ", \"positions\": " + std::to_string (c.positions)
                                 : std::string())
             + ", \"low\": " + num (c.low)
             + ", \"high\": " + num (c.high)
             + (c.once ? ", \"once\": true" : "")
             + (c.pairedWith.empty() ? std::string() : ", \"paired_with\": " + q (c.pairedWith))
             + [&c, &num]
               {
                   if (c.byPosition.empty()) return std::string();
                   std::string p = ", \"by_position\": [";
                   for (size_t k = 0; k < c.byPosition.size(); ++k)
                       p += (k ? ", " : "") + num (c.byPosition[k]);
                   return p + "]";
               }()
             + [&c, &q, &num]
               {
                   if (c.picks.empty()) return std::string();
                   std::string p = ", \"picks\": { ";
                   for (size_t i = 0; i < c.picks.size(); ++i)
                   {
                       p += (i ? ", " : "") + q (c.picks[i].first) + ": [";
                       for (size_t k = 0; k < c.picks[i].second.size(); ++k)
                           p += (k ? ", " : "") + num (c.picks[i].second[k]);
                       p += "]";
                   }
                   return p + " }";
               }()
             + " }";

    if (ctl.empty())
        return "\"controls\": {}";

    return "\"controls\": {\n" + ctl + "\n  }";
}

// Replaces just the "controls" block in an existing profile and leaves every
// other byte of the file alone.
//
// Rewriting the whole file from toJson() cost a profile all of its comments the
// first time someone pressed Save - and in these files the comments are the
// findings: which note range a plugin actually sounds in, why it is not the
// range you would expect, which of its two modes the file is for. None of that
// can be regenerated by writing the struct back out. So a save edits in place
// and touches nothing it did not come to change.
//
// Returns false when there is no controls block to replace, so the caller can
// fall back to writing a fresh file.
// Locates a  "key": { ... }  block in already-loaded profile text, reporting
// where the key starts and where its closing brace sits.
//
// Split out of spliceNamedBlock so that reading a block and replacing one walk
// the file the same way. Two scanners that agree by inspection are two scanners
// that stop agreeing.
static bool findNamedBlock (const std::string& text, const std::string& key,
                            size_t& at, size_t& close)
{
    // Find the key outside of a comment AND outside a string, so neither the
    // explanation written above a controls block nor a control someone named
    // "controls" is mistaken for the block itself.
    //
    // Strings were not tracked here before. That mattered in both directions: a
    // "//" inside a string value swallowed the rest of that line, and a quoted
    // key name inside a string value matched as if it were the key - which
    // would have spliced the new block over whatever followed, in a file whose
    // comments are the measurements. Nothing in the profiles today triggers
    // either, but a control's name is typed by hand and reaches this text.
    // The key is itself a quoted string, so it cannot be found by skipping every
    // string: the walk stops at each one, compares, and only then steps over it.
    at = std::string::npos;
    for (size_t i = 0; i + 1 < text.size(); ++i)
    {
        if (text[i] == '/' && text[i + 1] == '/')
        {
            while (i < text.size() && text[i] != '\n') ++i;
            continue;
        }

        if (text[i] == '/' && text[i + 1] == '*')
        {
            const size_t end = text.find ("*/", i + 2);
            i = (end == std::string::npos) ? text.size() : end + 1;
            continue;
        }

        if (text[i] != '"')
            continue;

        if (text.compare (i, key.size(), key) == 0)
        {
            // A key is followed by a colon. A string that merely reads the same
            // as the key - a control someone named "controls", or a note
            // quoting one - is a value, and is stepped over instead.
            size_t after = i + key.size();
            while (after < text.size() && std::isspace (static_cast<unsigned char> (text[after])))
                ++after;

            if (after < text.size() && text[after] == ':')
            {
                at = i;
                break;
            }
        }

        ++i;
        while (i < text.size() && text[i] != '"')
            i += (text[i] == '\\') ? 2 : 1;
    }

    if (at == std::string::npos) return false;

    // Where the VALUE starts, which is after the key's colon - not "the next
    // brace somewhere in the file".
    //
    // This used to be text.find('{', at), on the assumption that every block
    // worth splicing is an object. Every one was, until a scalar needed
    // writing: "highest_note": 67 has no brace of its own, so the search ran
    // on and found the NEXT object in the file - and the splice then replaced
    // everything from the key to the end of that object.
    //
    // It ate MODO's entire articulations block. Thirty-nine lines: every
    // keyswitch, every controller, and the reasoning for each, none of which
    // can be regenerated from anything. The file was still valid JSON
    // afterwards, which is the worst part - nothing looked wrong.
    size_t i = at + key.size();
    while (i < text.size() && std::isspace (static_cast<unsigned char> (text[i]))) ++i;
    if (i >= text.size() || text[i] != ':') return false;
    ++i;
    while (i < text.size() && std::isspace (static_cast<unsigned char> (text[i]))) ++i;
    if (i >= text.size()) return false;

    const size_t open = i;
    close = std::string::npos;

    if (text[open] == '{' || text[open] == '[')
    {
        // Walk to the matching close. A control's name is user-typed, so a
        // brace inside a string still has to be ignored.
        const char opener = text[open];
        const char closer = (opener == '{') ? '}' : ']';

        int depth = 0;
        bool inString = false;

        for (size_t k = open; k < text.size(); ++k)
        {
            const char ch = text[k];

            if (inString)
            {
                if (ch == '\\') { ++k; continue; }
                if (ch == '"') inString = false;
                continue;
            }

            // Comments are not code: a quote or a brace inside one must not
            // change what the walk believes (audit B-13, 2026-11-28).
            if (ch == '/' && k + 1 < text.size() && text[k + 1] == '/')
            {
                while (k < text.size() && text[k] != '\n') ++k;
                continue;
            }
            if (ch == '/' && k + 1 < text.size() && text[k + 1] == '*')
            {
                const size_t end = text.find ("*/", k + 2);
                if (end == std::string::npos) break;
                k = end + 1;
                continue;
            }

            if (ch == '"') { inString = true; continue; }
            if (ch == opener) ++depth;
            else if (ch == closer && --depth == 0) { close = k; break; }
        }
    }
    else if (text[open] == '"')
    {
        for (size_t k = open + 1; k < text.size(); ++k)
        {
            if (text[k] == '\\') { ++k; continue; }
            if (text[k] == '"') { close = k; break; }
        }
    }
    else
    {
        // A number, or true/false/null. It ends where the object it sits in
        // says it does: the next comma or closing brace at this level.
        for (size_t k = open; k < text.size(); ++k)
        {
            const char ch = text[k];
            if (ch == ',' || ch == '}' || ch == ']' || ch == '\n')
            {
                close = k - 1;
                break;
            }
        }

        // Trim trailing space so the replacement does not inherit it.
        while (close != std::string::npos && close > open
               && std::isspace (static_cast<unsigned char> (text[close])))
            --close;
    }

    return close != std::string::npos;
}

// Writes a file by building it beside the original and then moving it into
// place, so the original is only replaced once the replacement is complete.
//
// Every save here used to open the profile with std::ios::trunc, which destroys
// the file BEFORE knowing the write will succeed. A full disk, a permissions
// change, a crash, a host pulled down mid-save - any of them left a truncated
// or empty profile, and these files hold measurements that cannot be
// regenerated: the note range an instrument actually sounds in, which of its
// modes the file describes, which keyswitch is which. Losing one costs an
// evening at the keyboard with a notepad.
//
// A rename within a directory is the closest thing to atomic that a filesystem
// offers, and it is the difference between "the save failed" and "the profile
// is gone".
static bool writeFileAtomically (const std::string& path, const std::string& text,
                                 std::string& error)
{
    const std::string temp = path + ".tmp";

    {
        std::ofstream f (utf8Path (temp), std::ios::binary | std::ios::trunc);
        if (! f)
        {
            error = "could not open " + temp + " for writing";
            return false;
        }

        f.write (text.data(), static_cast<std::streamsize> (text.size()));
        f.flush();

        if (! f)
        {
            error = "failed while writing " + temp;
            std::error_code ignored;
            std::filesystem::remove (utf8Path (temp), ignored);
            return false;
        }
    }

    // Replaced in ONE step. This used to delete the original first, because
    // std::rename will not overwrite on Windows - so if the move then failed
    // (an antivirus holding the new file for a moment), the profile was gone
    // and only the temp file was left. std::filesystem::rename overwrites
    // (MoveFileEx with REPLACE_EXISTING), so the original stays until the new
    // one is in place.
    std::error_code ec;
    std::filesystem::rename (utf8Path (temp), utf8Path (path), ec);
    if (ec)
    {
        error = "could not move " + temp + " into place: " + ec.message();
        return false;
    }

    error.clear();
    return true;
}

static bool readWholeFile (const std::string& path, std::string& text)
{
    std::ifstream in (utf8Path (path), std::ios::binary);
    if (! in) return false;

    text.assign ((std::istreambuf_iterator<char> (in)),
                  std::istreambuf_iterator<char>());
    return ! text.empty();
}

static bool spliceNamedBlock (const std::string& path, const std::string& key,
                              const std::string& block, std::string& out)
{
    std::string text;
    if (! readWholeFile (path, text)) return false;

    size_t at = 0, close = 0;
    if (! findNamedBlock (text, key, at, close)) return false;

    out = text.substr (0, at) + block + text.substr (close + 1);
    return true;
}

// Replaces one named block in a profile file and leaves the rest alone, so a
// calibrated value can be written back without regenerating a file whose
// comments record what was measured. `block` is the whole replacement including
// the key, e.g.  "chord_zone": { "lowest_note": 60, "highest_note": 84 }
bool parseControlsJson (const std::string& text, ControlSet& out)
{
    // Wrapped in braces because toJson emits the block on its own, without the
    // object around it - it is written to be spliced into a profile.
    std::string err;
    const Json j = Json::parse ("{\n" + text + "\n}", err);
    if (! j.isObject())
        return false;

    loadControls (j, out);
    return true;
}

bool extractProfileBlock (const std::string& path, const std::string& key,
                          std::string& block)
{
    std::string text;
    if (! readWholeFile (path, text)) return false;

    size_t at = 0, close = 0;
    if (! findNamedBlock (text, "\"" + key + "\"", at, close)) return false;

    block = text.substr (at, close + 1 - at);
    return true;
}

// A song is not a profile. A song file names its instrument profiles by path, and
// nothing stops one from naming ANOTHER song - or any other JSON file - as its
// guitar; Save mappings and Calibrate then wrote straight into it (audit S-4,
// 2026-11-28). A file with a "sections" list is a song, whatever it is being
// used as, and is never written into.
static bool isSongFile (const std::string& path)
{
    std::string text;
    if (! readWholeFile (path, text)) return false;
    std::string err;
    const Json j = Json::parse (text, err);
    return j.isObject() && j["sections"].isArray();
}

bool spliceProfileBlock (const std::string& path, const std::string& key,
                         const std::string& block, std::string& error)
{
    if (isSongFile (path))
    {
        error = path + ": this is a song file, not an instrument profile - not writing into it";
        return false;
    }

    std::string text;
    if (! spliceNamedBlock (path, "\"" + key + "\"", block, text))
    {
        error = path + ": no \"" + key + "\" block to write into";
        return false;
    }

    return writeFileAtomically (path, text, error);
}

bool saveControlsInto (const std::string& path, const ControlSet& controls,
                       std::string& error)
{
    if (isSongFile (path))
    {
        error = path + ": this is a song file, not an instrument profile - not writing into it";
        return false;
    }

    std::string text;
    if (! spliceNamedBlock (path, "\"controls\"", controls.toJson(), text))
    {
        // Nothing to splice into means the file has no controls block at all.
        // Adding one is safe; rewriting the file from a struct is not, so the
        // block is appended rather than the file regenerated.
        error = path + ": no \"controls\" block to write into";
        return false;
    }

    // KEEP THE OLD FILE when it has comments in it, because this write is
    // lossy and there is no other copy.
    //
    // The block is regenerated from the ControlSet, so every comment INSIDE it
    // is discarded - the mappings survive, the reasoning does not. Pressing
    // "Save mappings" after removing one control from Shreddage on 2026-09-13
    // took fifty lines of it: why the pickup is a three-position select rather
    // than a switch, why xtra attack follows intensity rather than random, why
    // four settings are deliberately left on "none". None of that was asked
    // for and none of it was recoverable from the file afterwards.
    //
    // These profiles are hand-written and heavily annotated on purpose, and the
    // annotations are most of their value: they are what stops the next person
    // re-making a decision that was already measured. A one-line backup is a
    // cheap price for never losing them again.
    //
    // Only when there IS something to lose, and named ".json.bak" so an
    // installer globbing *.json never ships one.
    std::string original;
    if (readWholeFile (path, original) && original.find ("//") != std::string::npos)
    {
        std::string ignored;
        writeFileAtomically (path + ".bak", original, ignored);
    }

    return writeFileAtomically (path, text, error);
}

bool PhraseProfile::save (const std::string& path, std::string& error) const
{
    if (saveControlsInto (path, controls, error))
        return true;

    // A phrase profile can be written from scratch, because toJson knows how to
    // spell one. The other profile types cannot, so only this one falls back.
    if (! writeFileAtomically (path, toJson(), error))
        return false;

    error.clear();
    return true;
}

void PhraseProfile::setKeyFor (PhraseFeel f, int note)
{
    const size_t i = static_cast<size_t> (f);
    if (i >= phraseKeys.size())
        return;

    phraseKeys[i].note = clampInt (note, -1, 127);
    phraseKeys[i].cc   = -1;   // setting a note replaces a controller mapping
}

PhraseProfile::PhraseSwitch PhraseProfile::switchFor (PhraseFeel f) const
{
    const size_t i = static_cast<size_t> (f);
    return i < phraseKeys.size() ? phraseKeys[i] : PhraseSwitch();
}

PhraseProfile::PhraseSwitch PhraseProfile::switchFor (LeadArtic a) const
{
    const size_t i = static_cast<size_t> (a);
    return i < leadArtics.size() ? leadArtics[i] : PhraseSwitch();
}

int PhraseProfile::keyFor (PhraseFeel f) const
{
    const size_t i = static_cast<size_t> (f);
    if (i >= phraseKeys.size())
        return -1;

    // A controller wins over a note, so a feel selected by controller has NO
    // note as far as the rest of the engine is concerned. The keyswitch beside
    // it in the file is a record of what the instrument used to be told, kept
    // so nobody reads it off the Articulations page twice.
    //
    // Returning it here would have Calibrate offering a step that presses a key
    // the arrangement never presses - a test of something that is not happening.
    if (phraseKeys[i].byControl())
        return -1;

    return phraseKeys[i].note;
}

std::vector<std::pair<PhraseFeel, int>> PhraseProfile::allPhraseKeys() const
{
    // Notes only, because this feeds the Calibrate screen and calibration works
    // by playing a note and listening for it. A feel selected by controller has
    // no note to press - it is checked by watching the instrument's own display
    // while the arrangement runs, not by auditioning it here.
    std::vector<std::pair<PhraseFeel, int>> out;
    for (size_t i = 0; i < phraseKeys.size(); ++i)
        if (! phraseKeys[i].byControl() && phraseKeys[i].note >= 0)
            out.emplace_back (static_cast<PhraseFeel> (i), phraseKeys[i].note);
    return out;
}

bool PhraseProfile::load (const std::string& path, PhraseProfile& out, std::string& error)
{
    Json j;
    if (! Json::parseFile (path, j, error))
        return false;

    if (! j.isObject())
    {
        error = path + ": top level must be a JSON object";
        return false;
    }

    out = PhraseProfile();

    out.name              = j.stringOr ("name", out.name);
    out.id                = j.stringOr ("id", out.id);
    out.instrument        = j.stringOr ("instrument", "");
    out.volumeReachable   = j.boolOr ("volume_reachable", true);
    out.channel           = clampInt (j.intOr ("channel", out.channel), 1, 16);
    out.velocityMin       = clampInt (j.intOr ("velocity_min", out.velocityMin), 1, 127);
    out.velocityMax       = clampInt (j.intOr ("velocity_max", out.velocityMax), 1, 127);
    {
        const std::string mode = j.stringOr ("mode", "phrase");
        out.strokeMode   = (mode == "strokes");
        out.patternMode  = (mode == "patterns");
        out.phraseDriven = (mode != "notes" && mode != "strokes" && mode != "patterns");
    }
    {
        const Json& st = j["strokes"];
        if (st.isObject())
        {
            static const char* kPc[12] = { "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B" };
            const Json& ck = st["chord_keys"];
            if (ck.isObject())
                for (int pc = 0; pc < 12; ++pc)
                    out.strokeChordKey[pc] = clampInt (ck.intOr (kPc[pc], -1), -1, 127);
            static const char* kType[7] = { "maj", "min", "7", "sus4", "sus2", "dim", "5" };
            const Json& tk = st["chord_type_keys"];
            if (tk.isObject())
                for (int t = 0; t < 7; ++t)
                    out.strokeTypeKey[t] = clampInt (tk.intOr (kType[t], -1), -1, 127);
            out.strokeDown    = clampInt (st.intOr ("down", -1), -1, 127);
            out.strokeUp      = clampInt (st.intOr ("up", -1), -1, 127);
            out.strokePalm    = clampInt (st.intOr ("palm_mute", -1), -1, 127);
            out.strokeHitDown = clampInt (st.intOr ("down_hit", -1), -1, 127);
            out.strokeHitUp   = clampInt (st.intOr ("up_hit", -1), -1, 127);
            out.strokeStop    = clampInt (st.intOr ("stop", -1), -1, 127);
            out.strokeChordLeadTicks = clampInt (st.intOr ("chord_lead_ticks", out.strokeChordLeadTicks), 1, 240);
            out.strokeStopGapTicks   = clampInt (st.intOr ("stop_gap_ticks", out.strokeStopGapTicks), 1, 1920);
        }
    }
    {
        // Electric Sunburst's map (see patternMode): a pattern slot key per
        // feel, by the feel's name, plus the ending key and the timings.
        const Json& pt = j["patterns"];
        if (pt.isObject())
        {
            const Json& slots = pt["slots"];
            if (slots.isObject())
                for (int f = 0; f < 8; ++f)
                    out.patternSlotKey[f] = clampInt (slots.intOr (phraseFeelName (static_cast<PhraseFeel> (f)), -1), -1, 127);
            out.patternEndingKey  = clampInt (pt.intOr ("ending", -1), -1, 127);
            out.patternLeadTicks  = clampInt (pt.intOr ("lead_ticks", out.patternLeadTicks), 1, 480);
            out.patternBreakTicks = clampInt (pt.intOr ("break_ticks", out.patternBreakTicks), 1, 7680);
            out.patternImpactLow  = std::clamp (pt.numberOr ("impact_low",  out.patternImpactLow),  -1.0, 1.0);
            out.patternImpactHigh = std::clamp (pt.numberOr ("impact_high", out.patternImpactHigh), -1.0, 1.0);
        }
    }
    out.phraseLeadTicks   = std::max (1, j.intOr ("phrase_lead_ticks", out.phraseLeadTicks));
    out.phraseBlipTicks   = std::max (1, j.intOr ("phrase_blip_ticks", out.phraseBlipTicks));
    out.phraseVelocity    = clampInt (j.intOr ("phrase_velocity", out.phraseVelocity), 1, 127);
    out.strumTicks        = clampInt (j.intOr ("strum_ticks", out.strumTicks), 0, 240);
    out.sourcePath        = path;
    out.needsVerification = j.boolOr ("needs_verification", false);
    out.verificationNote  = j.stringOr ("verification_note", "");

    if (out.velocityMax < out.velocityMin)
        std::swap (out.velocityMin, out.velocityMax);
    out.sourcePath = path;

    const Json& zone = j["chord_zone"];
    if (zone.isObject())
    {
        out.chordLowest  = clampInt (zone.intOr ("lowest_note", out.chordLowest), 0, 127);
        out.chordHighest = clampInt (zone.intOr ("highest_note", out.chordHighest), 0, 127);
        if (out.chordHighest < out.chordLowest)
            std::swap (out.chordLowest, out.chordHighest);
    }

    out.keyswitchesVerified = j.boolOr ("keyswitches_verified", false);

    const Json& legato = j["legato"];
    if (legato.isObject())
    {
        out.legatoOverlapTicks       = clampInt (legato.intOr ("overlap_ticks", 0), 0, 120);
        out.legatoMaxLeapSemitones   = clampInt (legato.intOr ("max_leap_semitones", 2), 0, 24);
    }

    const Json& vib = j["vibrato"];
    if (vib.isObject())
    {
        out.vibratoCC    = clampInt (vib.intOr ("cc", -1), -1, 127);
        out.vibratoDepth = clampInt (vib.intOr ("depth", 90), 0, 127);
        out.vibratoTicks = clampInt (vib.intOr ("ticks", 160), 1, 960);
    }

    const Json& bend = j["bend"];
    if (bend.isObject())
    {
        out.canBend            = true;
        out.bendRangeSemitones = bend.numberOr ("range_semitones", 2.0);
        out.bendSemitones      = bend.numberOr ("reach_semitones", 2.0);
        out.bendTicks          = clampInt (bend.intOr ("ticks", 90), 1, 960);

        if (out.bendRangeSemitones < 0.01) out.bendRangeSemitones = 2.0;

        // Asking for more bend than the wheel can reach lands short of the note
        // it was aiming at, which is out of tune rather than expressive.
        if (out.bendSemitones > out.bendRangeSemitones)
            out.bendSemitones = out.bendRangeSemitones;
    }

    loadControls (j, out.controls);

    const Json& phrases = j["phrases"];
    if (phrases.isObject())
    {
        for (const std::string& key : phrases.keys())
        {
            bool ok = false;
            const PhraseFeel f = phraseFeelFromName (key, ok);
            if (! ok)
            {
                error = path + ": unknown phrase feel \"" + key + "\"";
                return false;
            }

            // Either a bare note, or an object naming a controller. The same
            // two forms bass articulations have taken since they were written,
            // so an instrument offering both is described the same way wherever
            // it appears in this project.
            const Json& value = phrases[key];
            PhraseSwitch sw;

            if (value.isObject())
            {
                sw.cc    = clampInt (value.intOr ("cc", -1), -1, 127);
                sw.value = clampInt (value.intOr ("value", 0), 0, 127);

                // A keyswitch may sit alongside a cc, and the cc wins. That
                // lets a profile keep the note it used to use as a record
                // without sending it - the numbers were measured off the
                // instrument once and are worth not having to find again.
                sw.note  = clampInt (value.intOr ("keyswitch", -1), -1, 127);
            }
            else if (! value.isNull())
            {
                sw.note = clampInt (value.asInt (-1), -1, 127);
            }

            out.phraseKeys[static_cast<size_t> (f)] = sw;
        }
    }

    // Where on the neck, per feel. Same two forms as everything else here.
    const Json& fretting = j["fretting"];
    if (fretting.isObject())
    {
        for (const std::string& key : fretting.keys())
        {
            bool ok = false;
            const PhraseFeel f = phraseFeelFromName (key, ok);
            if (! ok)
            {
                error = path + ": unknown phrase feel \"" + key + "\" in \"fretting\"";
                return false;
            }

            const Json& value = fretting[key];
            PhraseSwitch sw;

            if (value.isObject())
            {
                sw.cc    = clampInt (value.intOr ("cc", -1), -1, 127);
                sw.value = clampInt (value.intOr ("value", 0), 0, 127);
                sw.note  = clampInt (value.intOr ("keyswitch", -1), -1, 127);
            }
            else if (! value.isNull())
            {
                sw.note = clampInt (value.asInt (-1), -1, 127);
            }

            out.frettingKeys[static_cast<size_t> (f)] = sw;
        }
    }

    // Where the hand sits, per feel. One keyswitch note for all of them and a
    // fret number each - see the note on handFrets.
    out.handKeyswitch = clampInt (j.intOr ("hand_position_keyswitch", -1), -1, 127);

    const Json& hand = j["hand_position"];
    if (hand.isObject())
    {
        for (const std::string& key : hand.keys())
        {
            bool ok = false;
            const PhraseFeel f = phraseFeelFromName (key, ok);
            if (! ok)
            {
                error = path + ": unknown phrase feel \"" + key + "\" in \"hand_position\"";
                return false;
            }

            // 1..24 frets. Clamped rather than rejected: a fret number out of
            // range is a typo, and refusing to load the whole profile over one
            // would take the instrument away for a mistake worth ignoring.
            out.handFrets[static_cast<size_t> (f)] = clampInt (hand[key].asInt (0), 0, 24);
        }
    }

    // The per-note gestures, in the same two forms. Same parsing, deliberately:
    // on this instrument a gesture and a section style are selected by the same
    // mechanism, so describing them differently would be a distinction the
    // hardware does not make.
    out.rakeVelocity = clampInt (j.intOr ("rake_velocity", 0), 0, 127);
    out.keyswitchWithControl = j.boolOr ("keyswitch_with_cc", false);
    out.rakeAsPrelude        = j.boolOr ("rake_as_prelude", false);
    out.slideKeyswitch       = clampInt (j.intOr ("slide_keyswitch", -1), -1, 127);

    const Json& fx = j["fx_keys"];
    if (fx.isObject())
    {
        out.fretNoiseKey  = clampInt (fx.intOr ("fret_noise",  -1), -1, 127);
        out.slideNoteKey  = clampInt (fx.intOr ("slide_note",  -1), -1, 127);
        out.thrashNoteKey = clampInt (fx.intOr ("thrash_note", -1), -1, 127);
    }
    const Json& pk = j["picking_keys"];
    if (pk.isObject())
    {
        out.pickUpKey        = clampInt (pk.intOr ("up",        -1), -1, 127);
        out.pickDownKey      = clampInt (pk.intOr ("down",      -1), -1, 127);
        out.pickAlternateKey = clampInt (pk.intOr ("alternate", -1), -1, 127);
        out.pickEconomyKey   = clampInt (pk.intOr ("economy",   -1), -1, 127);
    }

    const Json& artics = j["lead_articulations"];
    if (artics.isObject())
    {
        for (const std::string& key : artics.keys())
        {
            bool ok = false;
            const LeadArtic a = leadArticFromName (key, ok);
            if (! ok)
            {
                error = path + ": unknown lead articulation \"" + key + "\"";
                return false;
            }

            const Json& value = artics[key];
            PhraseSwitch sw;

            if (value.isObject())
            {
                sw.cc    = clampInt (value.intOr ("cc", -1), -1, 127);
                sw.value = clampInt (value.intOr ("value", 0), 0, 127);
                sw.note  = clampInt (value.intOr ("keyswitch", -1), -1, 127);
            }
            else if (! value.isNull())
            {
                sw.note = clampInt (value.asInt (-1), -1, 127);
            }

            out.leadArtics[static_cast<size_t> (a)] = sw;
        }
    }

    return true;
}

std::string PhraseProfile::strokesJson() const
{
    static const char* kPc[12] = { "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B" };
    static const char* kType[7] = { "maj", "min", "7", "sus4", "sus2", "dim", "5" };
    std::string j = "\"strokes\": {\n    \"chord_keys\": { ";
    for (int pc = 0; pc < 12; ++pc)
        j += std::string (pc ? ", " : "") + "\"" + kPc[pc] + "\": " + std::to_string (strokeChordKey[pc]);
    j += " },\n";
    bool anyType = false;
    for (int t = 0; t < 7; ++t) anyType = anyType || strokeTypeKey[t] >= 0;
    if (anyType)
    {
        j += "    \"chord_type_keys\": { ";
        for (int t = 0; t < 7; ++t)
            j += std::string (t ? ", " : "") + "\"" + kType[t] + "\": " + std::to_string (strokeTypeKey[t]);
        j += " },\n";
    }
    j += "    \"down\": " + std::to_string (strokeDown) + ", \"up\": " + std::to_string (strokeUp)
       + ", \"palm_mute\": " + std::to_string (strokePalm) + ", \"down_hit\": " + std::to_string (strokeHitDown)
       + ", \"up_hit\": " + std::to_string (strokeHitUp) + ", \"stop\": " + std::to_string (strokeStop) + ",\n";
    j += "    \"chord_lead_ticks\": " + std::to_string (strokeChordLeadTicks)
       + ",\n    \"stop_gap_ticks\": " + std::to_string (strokeStopGapTicks) + "\n  }";
    return j;
}

std::string PhraseProfile::patternsJson() const
{
    std::string j = "\"patterns\": {\n    \"slots\": { ";
    bool first = true;
    for (int f = 0; f < 8; ++f)
    {
        if (patternSlotKey[f] < 0) continue;
        j += std::string (first ? "" : ", ") + "\"" + phraseFeelName (static_cast<PhraseFeel> (f)) + "\": " + std::to_string (patternSlotKey[f]);
        first = false;
    }
    char impact[96];
    std::snprintf (impact, sizeof impact, "\"impact_low\": %.2f, \"impact_high\": %.2f", patternImpactLow, patternImpactHigh);
    j += " },\n    \"ending\": " + std::to_string (patternEndingKey)
       + ", \"lead_ticks\": " + std::to_string (patternLeadTicks)
       + ", \"break_ticks\": " + std::to_string (patternBreakTicks) + ",\n    " + impact + "\n  }";
    return j;
}

void PhraseProfile::render (const PhrasePart& part, MidiTrack& track) const
{
    // ---- a PATTERN instrument (see patternMode) ----------------------------
    if (patternMode)
    {
        controls.render (part.controls, channel, phraseLeadTicks, track);

        std::vector<ChordIntent> cs (part.chords.begin(), part.chords.end());
        std::stable_sort (cs.begin(), cs.end(), [] (const ChordIntent& a, const ChordIntent& b) { return a.tick < b.tick; });

        const auto phraseAt = [&part] (int t)
        {
            PhraseIntent f;
            for (const PhraseIntent& p : part.phrases)
            {
                if (p.tick > t) break;
                f = p;
            }
            return f;
        };
        // The slot for a feel; a feel with no slot of its own borrows the
        // first one that has (driving, open, sparse, busy, muted).
        const auto slotFor = [this] (PhraseFeel feel)
        {
            const int f = static_cast<int> (feel);
            if (f >= 0 && f < 8 && patternSlotKey[f] >= 0) return patternSlotKey[f];
            for (PhraseFeel g : { PhraseFeel::Driving, PhraseFeel::Open, PhraseFeel::Sparse, PhraseFeel::Busy, PhraseFeel::Muted })
                if (patternSlotKey[static_cast<int> (g)] >= 0) return patternSlotKey[static_cast<int> (g)];
            return -1;
        };
        // The harmony as notes in the chord range - root at the bottom, the
        // rest stacked above it. Its voicing generator turns that into a
        // guitar voicing; a power chord (no third) stays root and fifth.
        const auto voicing = [this] (const ChordIntent& c)
        {
            const int lo = std::max (0, chordLowest);
            const int root = lo + ((((c.rootPc - lo) % 12) + 12) % 12);
            std::vector<int> v { root };
            if (c.thirdSemis >= 0)   v.push_back (root + c.thirdSemis);
            if (c.fifthSemis >= 0)   v.push_back (root + c.fifthSemis);
            if (c.seventhSemis >= 0) v.push_back (root + c.seventhSemis);
            for (int& n : v) n = std::min (n, std::max (chordHighest, lo));
            std::sort (v.begin(), v.end());
            v.erase (std::unique (v.begin(), v.end()), v.end());
            return v;
        };
        const auto sameHarmony = [] (const ChordIntent& a, const ChordIntent& b)
        {
            return a.rootPc == b.rootPc && a.thirdSemis == b.thirdSemis
                && a.fifthSemis == b.fifthSemis && a.seventhSemis == b.seventhSemis;
        };

        const int lead = patternLeadTicks;
        const int blip = std::max (1, phraseBlipTicks);
        std::vector<int> held;
        int heldFrom = 0, slotNow = -1, bendNow = 99999;

        size_t i = 0;
        while (i < cs.size())
        {
            if (cs[i].durationTicks <= 0) { ++i; continue; }

            // One held chord per run of strums on the same harmony with no
            // break between them; the instrument supplies the strumming.
            size_t k = i;
            int end = cs[i].tick + cs[i].durationTicks;
            while (k + 1 < cs.size() && sameHarmony (cs[k + 1], cs[i])
                   && cs[k + 1].tick - end < patternBreakTicks)
            {
                ++k;
                end = std::max (end, cs[k].tick + cs[k].durationTicks);
            }

            const int at = cs[i].tick;
            const int press = std::max (0, at - lead);
            const PhraseIntent ph = phraseAt (at);

            // Let go of the last chord just before this one - never overlapping.
            for (int n : held)
                track.addNoteOff (std::max (heldFrom + 1, press - 2), channel, n);
            held.clear();

            const int slot = slotFor (ph.feel);
            if (slot >= 0 && slot != slotNow)
            {
                track.addNoteOn  (std::max (0, press - 1), channel, slot, phraseVelocity);
                track.addNoteOff (std::max (1, press - 1 + blip), channel, slot);
                slotNow = slot;
            }

            const double impact = patternImpactLow + (patternImpactHigh - patternImpactLow) * std::clamp (ph.accent, 0.0, 1.0);
            const int bendKey = static_cast<int> (std::lround (impact * 100.0));
            if (bendKey != bendNow)
            {
                track.addPitchBend (std::max (0, press - 1), channel, impact, 1.0);
                bendNow = bendKey;
            }

            held = voicing (cs[i]);
            for (int n : held)
                track.addNoteOn (press, channel, n, phraseVelocity);
            heldFrom = press;

            // Before a break - or the end - the guitarist finishes the phrase:
            // the ending key, then the chord is let go.
            const int next = k + 1 < cs.size() ? cs[k + 1].tick : end + patternBreakTicks;
            if (next - end >= patternBreakTicks)
            {
                const int stopAt = std::max (heldFrom + 1, end - lead);
                if (patternEndingKey >= 0)
                {
                    track.addNoteOn  (stopAt, channel, patternEndingKey, velocityFor (ph.accent, velocityMin, velocityMax));
                    track.addNoteOff (stopAt + blip, channel, patternEndingKey);
                }
                for (int n : held)
                    track.addNoteOff (std::max (stopAt + 1, end - 2), channel, n);
                held.clear();
                slotNow = -1;   // after a break, say the pattern again
            }
            i = k + 1;
        }

        for (int n : held)
            track.addNoteOff (heldFrom + 1, channel, n);
        if (bendNow != 99999)
        {
            int last = 0;
            for (const ChordIntent& c : cs) last = std::max (last, c.tick + c.durationTicks);
            track.addPitchBend (last + 1, channel, 0.0, 1.0);   // Impact back to the middle
        }
        return;
    }

    // ---- a STROKE instrument (see strokeMode) ------------------------------
    if (strokeMode)
    {
        controls.render (part.controls, channel, phraseLeadTicks, track);

        std::vector<ChordIntent> cs (part.chords.begin(), part.chords.end());
        std::stable_sort (cs.begin(), cs.end(), [] (const ChordIntent& a, const ChordIntent& b) { return a.tick < b.tick; });

        // The section's feel at a tick: a muted section picks palm-muted strokes.
        const auto feelAt = [&part] (int t)
        {
            PhraseFeel f = PhraseFeel::Driving;
            for (const PhraseIntent& p : part.phrases)
            {
                if (p.tick > t) break;
                f = p.feel;
            }
            return f;
        };
        // Which chord-type key a chord needs (Guitar Strum); -1 when the
        // instrument has none for it.
        const auto typeKeyFor = [this] (const ChordIntent& c)
        {
            int t;
            if (c.thirdSemis < 0)                          t = 6;   // power
            else if (c.fifthSemis == 6)                    t = 5;   // diminished
            else if (c.thirdSemis == 5)                    t = 3;   // sus4
            else if (c.thirdSemis == 2)                    t = 4;   // sus2
            else if (c.thirdSemis == 4 && c.seventhSemis == 10) t = 2;   // dominant 7th
            else if (c.thirdSemis == 3)                    t = 1;   // minor
            else                                           t = 0;   // major
            if (strokeTypeKey[t] < 0 && t != 0 && t != 1)  // nothing for it: the triad it rests on
                t = (c.thirdSemis == 3) ? 1 : 0;
            return strokeTypeKey[t];
        };

        const int blip = std::max (1, phraseBlipTicks);
        int heldKey = -1, heldType = -1, heldFrom = 0, lastEnd = 0;

        for (size_t i = 0; i < cs.size(); ++i)
        {
            const ChordIntent& c = cs[i];
            if (c.durationTicks <= 0) continue;
            const int rootKey = strokeChordKey[((c.rootPc % 12) + 12) % 12];
            if (rootKey < 0) continue;
            const int typeKey = typeKeyFor (c);
            const int at = c.tick;
            const int fret = std::max (0, at - strokeChordLeadTicks);

            // A new chord: let go of the old one first (so the instrument changes
            // plainly rather than sliding on its own), then fret the new one.
            if (rootKey != heldKey || typeKey != heldType)
            {
                if (heldKey >= 0)
                    track.addNoteOff (std::max (heldFrom + 1, fret - 2), channel, heldKey);
                if (typeKey >= 0 && typeKey != heldType)
                {
                    track.addNoteOn  (std::max (0, fret - 1), channel, typeKey, phraseVelocity);
                    track.addNoteOff (std::max (1, fret - 1 + blip), channel, typeKey);
                }
                track.addNoteOn (fret, channel, rootKey, phraseVelocity);
                heldKey = rootKey; heldType = typeKey; heldFrom = fret;
            }

            // The stroke itself.
            const bool muted = feelAt (at) == PhraseFeel::Muted && strokePalm >= 0;
            int key = muted ? strokePalm : (c.strumUp && strokeUp >= 0 ? strokeUp : strokeDown);
            if (key < 0) continue;
            const int vel = velocityFor (c.accent, velocityMin, velocityMax);
            track.addNoteOn  (at, channel, key, vel);
            track.addNoteOff (at + blip, channel, key);

            // A rest after it is a rest: the strings are stopped. Not after a
            // palm-muted stroke, which dies by itself - a STOP on every chug
            // would put the stop noise on every note.
            const int end  = at + c.durationTicks;
            const int next = i + 1 < cs.size() ? cs[i + 1].tick : end + strokeStopGapTicks;
            if (strokeStop >= 0 && ! muted && next - end >= strokeStopGapTicks)
            {
                track.addNoteOn  (end, channel, strokeStop, vel);
                track.addNoteOff (end + blip, channel, strokeStop);
            }
            lastEnd = std::max (lastEnd, end);
        }

        if (heldKey >= 0)
            track.addNoteOff (std::max (heldFrom + 1, lastEnd + blip), channel, heldKey);
        return;
    }

    // Phrase keys are HELD, not tapped.
    //
    // This was measured, after a user reported the guitar cutting out: pressing
    // a phrase key and releasing it after ~50ms gives three per cent sustain and
    // the sound stops after about a sixth of a second. These instruments play
    // for as long as the key is down - they do not latch - so each phrase is
    // held until the next one begins, or until the last chord ends.
    if (phraseDriven && ! part.phrases.empty())
    {
        // Where the part stops sounding at all.
        int partEnd = 0;
        for (const ChordIntent& c : part.chords)
            partEnd = std::max (partEnd, c.tick + c.durationTicks);

        for (size_t i = 0; i < part.phrases.size(); ++i)
        {
            const PhraseIntent& p = part.phrases[i];
            const int key = keyFor (p.feel);
            if (key < 0)
                continue;   // this instrument has no such phrase; leave it as it was

            const int on = std::max (0, p.tick - phraseLeadTicks);

            // Held until the next phrase change, with a short gap so the two
            // holds do not overlap on the same key.
            int off = partEnd;
            for (size_t j = i + 1; j < part.phrases.size(); ++j)
            {
                if (keyFor (part.phrases[j].feel) < 0) continue;
                off = std::max (on + 1, part.phrases[j].tick - phraseLeadTicks - phraseBlipTicks);
                break;
            }

            if (off <= on)
                continue;

            track.addNoteOn  (on, channel, key, phraseVelocity);
            track.addNoteOff (off, channel, key);
        }
    }

    // ---- articulation keyswitches, for a notes instrument ------------------
    //
    // Tapped, not held. These latch: the switch selects an articulation and the
    // instrument stays on it until told otherwise, so holding it down would be
    // wrong and restating it on every note would flood the instrument.
    //
    // Sent ahead of the notes it applies to, and only when it changes - the same
    // rule the bass articulations follow, for the same reason.
    if (! phraseDriven && keyswitchesVerified && ! part.phrases.empty())
    {
        int lastKey = -1;
        int lastCC = -1, lastValue = -1;

        for (const PhraseIntent& p : part.phrases)
        {
            const PhraseSwitch sw = switchFor (p.feel);
            if (! sw.mapped())
                continue;   // no such articulation here; leave it as it is

            const int on = std::max (0, p.tick - phraseLeadTicks);

            // A controller where the instrument offers one. This is the safe
            // mechanism and the reason the CC form exists: a controller nothing
            // has learned does nothing, whereas a note aimed at the wrong
            // instrument gets PLAYED. That is not theoretical here - a guitar
            // once received another guitar's articulation switches and treated
            // every one of them as music.
            if (sw.byControl())
            {
                if (sw.cc == lastCC && sw.value == lastValue)
                    continue;   // already selected

                track.addCC (on, channel, sw.cc, sw.value);
                lastCC = sw.cc;
                lastValue = sw.value;
                lastKey = -1;   // whatever note was last sent no longer applies
                if (keyswitchWithControl && sw.note >= 0)
                {
                    track.addNoteOn  (on, channel, sw.note, phraseVelocity);
                    track.addNoteOff (on + std::max (1, phraseBlipTicks), channel, sw.note);
                }
                continue;
            }

            if (sw.note == lastKey)
                continue;

            track.addNoteOn  (on, channel, sw.note, phraseVelocity);
            track.addNoteOff (on + std::max (1, phraseBlipTicks), channel, sw.note);
            lastKey = sw.note;
            lastCC = lastValue = -1;
        }
    }

    // Control moves go out before anything they are meant to affect. A control
    // the profile does not map is skipped in silence: the generator is allowed
    // to ask for "more drive" from an instrument that has no such knob.
    controls.render (part.controls, channel, phraseLeadTicks, track);

    // A solo line. One note at a time, so each is stopped before the next
    // begins - a lead that overlaps itself stops reading as one player.
    //
    // Bends go on the notes a phrase is aiming at, and they bend *into* the
    // note rather than away from it: the sounding note starts a tone below the
    // target and the wheel carries it up to pitch. That is what a guitarist
    // does, and it is the only version that keeps the harmony intact - the
    // landing note was chosen because it is a chord tone, so bending up away
    // from it would leave the line off the chord at exactly the moment it is
    // supposed to agree with it.
    //
    // The wheel is a channel message, so every bend is followed by a return to
    // centre. A bend left hanging detunes everything the part plays afterwards.
    bool bendIsOffCentre = false;

    // Shakes a held note, then puts the controller back where it was found.
    //
    // Comes in AFTER the note has arrived rather than with it: a guitarist bends
    // up to the pitch and only then starts shaking it, and vibrato applied from
    // the attack sounds like a synthesiser LFO, which is exactly the thing this
    // is trying not to sound like.
    const auto shake = [this, &track] (int from, int to, bool wide = false)
    {
        // Wide vibrato goes further, and takes a little longer to open up -
        // so it needs a longer note, or its ramp runs on into the next one.
        const int depth = wide ? std::min (127, (vibratoDepth * 7) / 5) : vibratoDepth;
        const int comeIn = wide ? (vibratoTicks * 3) / 2 : vibratoTicks;
        if (vibratoCC < 0 || to - from < comeIn + 40)
            return;
        const int steps = 4;
        for (int i = 1; i <= steps; ++i)
            track.addCC (from + (comeIn * i) / steps, channel, vibratoCC,
                         (depth * i) / steps);

        // Always back to nothing, or every note after this one is shaking too.
        track.addCC (std::max (from + 1, to - 1), channel, vibratoCC, 0);
    };

    // Whatever the SECTION is on, so a per-note gesture can hand it back.
    //
    // A gesture costs three messages, not one: select it, play the note, put
    // the section's articulation back. The instrument holds one articulation at
    // a time and these latch, so a pinch harmonic left selected turns every
    // note after it into a squeal.
    PhraseSwitch sectionArtic;
    for (const PhraseIntent& p : part.phrases)
    {
        const PhraseSwitch sw = switchFor (p.feel);
        if (sw.mapped()) { sectionArtic = sw; break; }
    }

    // AND WHERE ON THE NECK. Sent once, before anything else in the part, so
    // the instrument has chosen its algorithm before the first note asks it to
    // place one.
    //
    // Before the articulation rather than after: both are keyswitches on the
    // same wire, and the fretting mode governs where every note of this section
    // lands while the articulation governs how one sounds. The wider decision
    // goes first.
    for (const PhraseIntent& p : part.phrases)
    {
        const int at = std::max (0, p.tick - phraseLeadTicks);

        const PhraseSwitch fret = frettingFor (p.feel);
        if (fret.mapped())
        {
            if (fret.byControl())
            {
                track.addCC (at, channel, fret.cc, fret.value);
            }
            else
            {
                track.addNoteOn  (at, channel, fret.note, phraseVelocity);
                track.addNoteOff (at + std::max (1, phraseBlipTicks), channel, fret.note);
            }
        }

        // And where the hand sits, which is the same note every time with a
        // different VELOCITY - the fret number. One tick later than the
        // fretting mode so the two never land on the same tick: they latch, and
        // an instrument reading two latching switches at one instant is a
        // question nobody has asked it before.
        const size_t fi = static_cast<size_t> (p.feel);
        if (handKeyswitch >= 0 && fi < handFrets.size() && handFrets[fi] > 0)
        {
            const int hv = clampInt (handFrets[fi], 1, 127);
            track.addNoteOn  (at + 1, channel, handKeyswitch, hv);
            track.addNoteOff (at + 1 + std::max (1, phraseBlipTicks), channel, handKeyswitch);
        }
    }

    // What the instrument was last told, so it is never told the same thing
    // twice. Two gestures of the same kind in a row selected the same
    // articulation twice - harmless in itself, and still worth not sending: a
    // repeated controller is noise, and noise on this wire is what a knob
    // sitting in MIDI Learn latches onto instead of the sweep meant for it.
    PhraseSwitch lastSelected;
    lastSelected.cc = -2;   // not -1, which an unmapped switch legitimately uses

    const auto selectArtic = [this, &track, &lastSelected] (const PhraseSwitch& sw, int at)
    {
        if (! sw.mapped())
            return;

        if (sw.cc == lastSelected.cc && sw.value == lastSelected.value
            && sw.note == lastSelected.note)
            return;

        lastSelected = sw;

        if (sw.byControl())
        {
            track.addCC (at, channel, sw.cc, sw.value);
            if (keyswitchWithControl && sw.note >= 0)
            {
                track.addNoteOn  (at, channel, sw.note, phraseVelocity);
                track.addNoteOff (at + std::max (1, phraseBlipTicks), channel, sw.note);
            }
            return;
        }

        track.addNoteOn  (at, channel, sw.note, phraseVelocity);
        track.addNoteOff (at + std::max (1, phraseBlipTicks), channel, sw.note);
    };

    int lastPickKey = -1;   // the picking mode the instrument was last told

    for (size_t i = 0; i < part.lead.size(); ++i)
    {
        const LeadIntent& n = part.lead[i];

        int pitch = n.pitch;
        while (pitch > chordHighest && chordHighest - chordLowest >= 12) pitch -= 12;
        while (pitch < chordLowest)                                      pitch += 12;
        if (pitch < chordLowest || pitch > chordHighest)
            continue;

        const bool haveNext = (i + 1 < part.lead.size());

        // How far ahead of itself a note starts sounding: a rake or a slide
        // plays a short note of its own first, and whatever came before must
        // be out of the way by then or the two would slur together.
        const auto preludeOf = [this] (const LeadIntent& m) -> int
        {
            if (m.artic == LeadArtic::Rake && rakeAsPrelude && rakeVelocity == 0
                && switchFor (LeadArtic::Rake).mapped())
                return 70;
            if (m.bendSemis > 0 && m.bendShape == LeadIntent::BendShape::Scoop && slideKeyswitch >= 0)
                return 110;
            return 0;
        };

        int end = n.tick + std::max (1, n.durationTicks);
        if (haveNext)
            end = std::min (end, part.lead[i + 1].tick - preludeOf (part.lead[i + 1]));
        end = std::max (n.tick + 1, end);

        const int reach = static_cast<int> (bendSemitones + 0.5);

        // ---- the gesture on this one note ----
        //
        // Selected a little ahead of the note, on the same lead the section
        // switches use, and handed back straight after it so the next note is
        // played normally. An instrument with no such gesture is left alone -
        // the generator is allowed to ask for a pinch harmonic from something
        // that has none.
        const PhraseSwitch gesture = switchFor (n.artic);

        // A TREMOLO RUN is written as the notes a hand would pick - so an
        // instrument without a looping tremolo plays exactly that - and an
        // instrument WITH one (Hydra, key 18) gets the run as one held note:
        // the loop does the picking. Later notes of the run are folded in.
        size_t runLast = i;   // the last note this one stands for
        if (n.artic == LeadArtic::Tremolo && gesture.mapped())
        {
            const bool continuesRun = i > 0 && part.lead[i - 1].artic == LeadArtic::Tremolo
                                   && part.lead[i - 1].pitch == n.pitch
                                   && n.tick - (part.lead[i - 1].tick + part.lead[i - 1].durationTicks) < 30;
            if (continuesRun)
                continue;

            size_t last = i;
            while (last + 1 < part.lead.size()
                   && part.lead[last + 1].artic == LeadArtic::Tremolo
                   && part.lead[last + 1].pitch == n.pitch
                   && part.lead[last + 1].tick - (part.lead[last].tick + part.lead[last].durationTicks) < 30)
                ++last;

            runLast = last;
            if (last > i)
            {
                end = part.lead[last].tick + std::max (1, part.lead[last].durationTicks);
                if (last + 1 < part.lead.size())
                    end = std::min (end, part.lead[last + 1].tick - preludeOf (part.lead[last + 1]));
                end = std::max (n.tick + 1, end);
            }
        }

        // ---- the FX keys and the pick direction (manual pp17, 35) ----
        {
            const auto blip = [&track, this] (int at, int key, int len)
            {
                track.addNoteOn  (std::max (0, at), channel, key, phraseVelocity);
                track.addNoteOff (std::max (1, at + len), channel, key);
            };

            // Pick direction: what the note asks for, else down-picked when
            // palm-muted (the chug) and alternate otherwise. Sent on a change
            // only, a little ahead of the note, like any switch.
            using PK = LeadIntent::Pick;
            const PK want = n.pick != PK::Auto ? n.pick
                          : n.artic == LeadArtic::Mute ? PK::Down : PK::Alternate;
            const int key = want == PK::Up ? pickUpKey : want == PK::Down ? pickDownKey
                          : want == PK::Economy ? pickEconomyKey : pickAlternateKey;
            if (key >= 0 && key != lastPickKey)
            {
                blip (n.tick - phraseLeadTicks - 2, key, std::max (1, phraseBlipTicks));
                lastPickKey = key;
            }

            // A fret squeak in the gap before the note, if there is a gap.
            if (n.fretNoise && fretNoiseKey >= 0)
            {
                const int prevEnd = i > 0 ? part.lead[i - 1].tick + part.lead[i - 1].durationTicks : 0;
                const int at = std::max (prevEnd + 10, n.tick - 160);
                if (at < n.tick - 40)
                    blip (at, fretNoiseKey, 30);
            }

            // Slide in from the far end of the neck: the key before the note.
            if (n.neckSlideIn && slideNoteKey >= 0)
                blip (n.tick - 20, slideNoteKey, 30);

            // Fall off the end: the same key DURING the note, near its end.
            if (n.slideOff && slideNoteKey >= 0 && end - n.tick >= 240)
                blip (std::max (n.tick + 120, end - 200), slideNoteKey, 30);

            // Re-picked: the thrash key, spread over the note.
            if (n.thrashRepeats > 0 && thrashNoteKey >= 0)
                for (int r = 1; r <= n.thrashRepeats; ++r)
                    blip (n.tick + (end - n.tick) * r / (n.thrashRepeats + 1), thrashNoteKey, 20);
        }

        const int  prelude     = preludeOf (n);
        const bool rakePrelude = prelude > 0 && n.artic == LeadArtic::Rake;
        const bool slideIn     = prelude > 0 && ! rakePrelude;
        const bool doGesture = n.artic != LeadArtic::Normal && gesture.mapped()
                               && ! (n.artic == LeadArtic::Rake && rakeVelocity > 0)
                               && ! rakePrelude;

        if (doGesture)
            selectArtic (gesture, std::max (0, n.tick - phraseLeadTicks));

        // The rake: its own short note on the Rake articulation, then straight
        // back to the section's for the note itself.
        if (rakePrelude)
        {
            const int at = std::max (0, n.tick - prelude);
            selectArtic (gesture, std::max (0, at - 8));
            track.addNoteOn  (at, channel, pitch, velocityFor (std::min (1.0, n.accent + 0.05), velocityMin, velocityMax));
            track.addNoteOff (std::max (at + 1, n.tick - 6), channel, pitch);
            if (sectionArtic.mapped())
                selectArtic (sectionArtic, std::max (at + 1, n.tick - 4));
        }

        // The slide: a grace note two below (above, at the bottom of the
        // range), the slide key held, running into the note.
        if (slideIn)
        {
            const int graceAt = std::max (0, n.tick - prelude);
            int grace = pitch - 2;
            if (grace < chordLowest) grace = pitch + 2;
            track.addNoteOn  (std::max (0, graceAt - 10), channel, slideKeyswitch, phraseVelocity);
            track.addNoteOn  (graceAt, channel, grace, velocityFor (n.accent, velocityMin, velocityMax));
            track.addNoteOff (n.tick + 24, channel, grace);
            track.addNoteOff (n.tick + 40, channel, slideKeyswitch);
        }

        // Only worth bending a note long enough to hear it arrive, and only if
        // the note it would start from is still on the instrument.
        //
        // Never on a gestured note. A pinch harmonic is a squeal at a fixed
        // pitch and a rake is a scrape across strings; bending into either is
        // two ideas fighting for the same note, and neither survives.
        // A note may ask for its own bend (bendSemis), not only a target. Its
        // bend takes at most half the note, so a short bent note still arrives.
        using BS = LeadIntent::BendShape;
        const BS   shape     = n.bendSemis > 0 ? n.bendShape : BS::Into;
        const int  reachHere = n.bendSemis > 0 ? n.bendSemis : reach;
        // A scoop is a slide, not a bend: over in a flash.
        const int  bendTime  = shape == BS::Scoop ? std::min (45, std::max (20, (end - n.tick) / 4))
                             : n.bendSemis > 0    ? std::min (bendTicks, std::max (60, (end - n.tick) / 2))
                                                  : bendTicks;
        const bool bendThisOne = canBend && (n.target || n.bendSemis > 0) && reachHere > 0 && ! doGesture && ! slideIn
                              && end - n.tick > bendTime + 20
                              && pitch - reachHere >= chordLowest;

        if (bendThisOne)
        {
            // Start flat by the reach, then climb to zero, so the note arrives
            // at the pitch that was written.
            const int sounded = pitch - reachHere;
            const int steps   = 6;
            const bool pre    = shape == BS::PreBend;

            // A pre-bend is struck already up: the wheel is there before the note.
            track.addPitchBend (n.tick, channel, pre ? static_cast<double> (reachHere) : 0.0, bendRangeSemitones);
            track.addNoteOn    (n.tick, channel, sounded,
                                (n.artic == LeadArtic::Rake && rakeVelocity > 0)
                                    ? rakeVelocity
                                    : velocityFor (n.accent, velocityMin, velocityMax));

            if (! pre)
                for (int st = 1; st <= steps; ++st)
                {
                    const double through = static_cast<double> (st) / steps;

                    // Eases out rather than climbing evenly: a bend is quick off the
                    // fret and slow as it reaches the note, and a linear one sounds
                    // like a pitch envelope instead of a finger.
                    const double shaped = 1.0 - (1.0 - through) * (1.0 - through);
                    track.addPitchBend (n.tick + (bendTime * st) / steps, channel,
                                        shaped * reachHere, bendRangeSemitones);
                }

            const int arrived = pre ? n.tick : n.tick + bendTime;

            if (shape == BS::Release || pre)
            {
                // Sings at the top, then comes down - slower than it went up, the
                // way a finger lets a string back. The note ends where it began.
                const int releaseTime = std::min ((bendTime * 3) / 2, std::max (60, (end - arrived) / 3));
                const int releaseAt   = std::max (arrived + 30, end - releaseTime - std::max (20, (end - arrived) / 6));
                shake (arrived, releaseAt, n.wideVibrato);
                for (int st = 1; st <= steps; ++st)
                {
                    const double through = static_cast<double> (st) / steps;
                    const double shaped  = through * through;          // slow off the top
                    track.addPitchBend (releaseAt + (releaseTime * st) / steps, channel,
                                        (1.0 - shaped) * reachHere, bendRangeSemitones);
                }
            }
            else
            {
                // Once the bend has arrived, not before.
                shake (arrived, end, n.wideVibrato);
            }

            track.addNoteOff   (end, channel, sounded);
            track.addPitchBend (end, channel, 0.0, bendRangeSemitones);
            bendIsOffCentre = false;
        }
        else
        {
            // A plain note must not inherit the previous one's bend.
            if (bendIsOffCentre)
            {
                track.addPitchBend (n.tick, channel, 0.0, bendRangeSemitones);
                bendIsOffCentre = false;
            }

            // Run into the next note, where the instrument asks for it. That
            // overlap is the whole trigger for a hammer-on or a pull-off on a
            // library that detects legato rather than keyswitching it.
            //
            // Never past the note after next, or a line would stack up three
            // deep, and never on a bent note - a bend ends with the wheel being
            // returned to centre, and overlapping would put that reset after the
            // following note had already started, which would sound it sharp.
            int off = end;

            // Never overlap into a note the phrase lands on.
            //
            // The outgoing note's note-off then arrives *inside* the note that
            // just started, and a monophonic instrument reads that as release -
            // the new note sounds for the twelve ticks of overlap and stops. On
            // a run of sixteenths nobody hears it, because another note arrives
            // a hundred and twenty ticks later. On a held note at the end of a
            // phrase it is a dead second in the middle of the solo, which is
            // exactly how it was reported.
            const bool nextIsHeld = haveNext && (part.lead[i + 1].target || part.lead[i + 1].bendSemis > 0);

            // Only where the instrument could actually hammer it. Anything
            // wider is picked, which is what a player does when the hand moves
            // - and it is what keeps a run from being one unbroken legato
            // chain, which on this instrument fades to nothing.
            const int leap = haveNext
                               ? std::abs (part.lead[i + 1].pitch - n.pitch)
                               : 128;

            // And never onto the SAME pitch. A repeated note cannot be hammered
            // - it is picked again - and overlapping it means the second note
            // starts while the first is held, then the first one's note-off
            // releases BOTH: the repeat sounds for the twelve ticks of overlap
            // and stops. Leap 0 passed "within two semitones" for years; the
            // CLI's MIDI files showed it as same-pitch re-strikes on the lead
            // channel, and the plugin was sending the identical pair.
            // Or wherever the note ASKS to slur into the next - but only where
            // a player really would: a tapped note, or a fast one, within a
            // fifth. Asked for on anything (2026-09-26), 38% of guitar 2's
            // notes came out hammered against v2.3.0's 17%, and a hammer-on is
            // a quieter, thinner sample than a pick: "i can barely hear it".
            const int  gapToNext = haveNext ? part.lead[i + 1].tick - n.tick : 1 << 30;
            const bool slurHere  = n.slur && leap <= 7
                                && (n.artic == LeadArtic::Tap || gapToNext <= 160);
            // And the plain step-wise legato only on FAST notes too: an eighth
            // or longer is picked, for the attack (heard 2026-09-27: the lines
            // "sound better" picked). Runs, trills and taps keep the hammer.
            const bool fastStep = leap <= legatoMaxLeapSemitones && gapToNext <= 200;

            // A LEGATO SLIDE: the note runs into the next with the slide key
            // held across the change, so the instrument glides there on the
            // same string instead of picking it (Hydra: Legato Slide, C0 on
            // the owner's map; the manual's range is up to 12 semitones).
            const bool glideHere = n.glide && slideKeyswitch >= 0 && haveNext && ! nextIsHeld
                                && leap >= 3 && leap <= 12 && legatoOverlapTicks > 0;
            if (glideHere)
            {
                const int nextStart = part.lead[i + 1].tick;
                track.addNoteOn  (std::max (n.tick + 1, nextStart - 10), channel, slideKeyswitch, phraseVelocity);
                track.addNoteOff (nextStart + 40, channel, slideKeyswitch);
            }

            if (legatoOverlapTicks > 0 && haveNext && ! nextIsHeld
                && leap > 0 && (fastStep || slurHere || glideHere))
            {
                const int nextStart = part.lead[i + 1].tick;
                const int nextEnd   = nextStart + std::max (1, part.lead[i + 1].durationTicks);
                off = std::min (nextStart + legatoOverlapTicks, nextEnd - 1);
                off = std::max (off, end);
            }

            // PALM-MUTE DYNAMICS (2026-09-27). On Hydra the velocity of a muted
            // note sets how muted it is - lighter is tighter and decays faster
            // (manual pp23, 33). A player digs in on the beat and rides the
            // notes between, so: the beat harder and more open, the eighth
            // between as written, the sixteenths lighter and tighter, and a
            // small fixed wobble so no two chugs are the same.
            double accentHere = n.accent;
            if (n.artic == LeadArtic::Mute)
            {
                const int inBeat = n.tick % 480;
                accentHere += inBeat < 30 || inBeat > 450 ? 0.08
                            : std::abs (inBeat - 240) < 30 ? 0.0
                                                          : -0.12;
                accentHere += (((n.tick / 60) * 7) % 5 - 2) * 0.012;
                accentHere = std::clamp (accentHere, 0.35, 1.0);
            }

            track.addNoteOn  (n.tick, channel, pitch,
                              (n.artic == LeadArtic::Rake && rakeVelocity > 0)
                                  ? rakeVelocity
                                  : velocityFor (accentHere, velocityMin, velocityMax));

            // A held note the phrase lands on gets vibrato whether or not it
            // was bent into - some landings are approached from above and are
            // not bent at all, and they should still be alive. And any note
            // that asks for it.
            if (n.target || n.vibrato || n.wideVibrato)
                shake (n.tick + std::max (60, bendTicks / 3), end, n.wideVibrato);

            track.addNoteOff (off, channel, pitch);
        }

        // Hand the section's articulation back. These latch, so a pinch
        // harmonic left selected turns every note after it into a squeal - and
        // the gesture is over the moment its note is.
        //
        // After the note-off rather than with it, or an instrument that reads
        // the switch first would apply the wrong articulation to the note
        // being released.
        //
        // BUT NOT WHEN ANOTHER GESTURE IS ALREADY COMING. A gesture is selected
        // a lead ahead of its note, and that lead reaches back past the end of
        // the note before it - so on two gestures close together the wire came
        // out as select, select, restore, restore, and the FIRST restore landed
        // after the second select and cancelled it. Measured on thrash bar 28
        // as 94, 94, 10, 10: two taps, and the second one silently undone.
        //
        // The next gesture's own select is the restore, so sending one here as
        // well is not just redundant, it is wrong.
        if (doGesture && sectionArtic.mapped())
        {
            // The note after this one - after the whole run, for a tremolo
            // that stood for several.
            const size_t nextIdx  = runLast + 1;
            const bool   haveNxt  = nextIdx < part.lead.size();
            const PhraseSwitch nextSw = haveNxt ? switchFor (part.lead[nextIdx].artic) : PhraseSwitch();

            // A LATCHING key (mute, staccato, tremolo) stays down until C-1
            // lets it go, and another gesture's select does not - a pinch after
            // a muted note would come out muted. So a key is always released
            // unless the next note wants that very same key.
            const bool sameKeyNext = haveNxt && gesture.note >= 0 && ! gesture.byControl()
                                  && nextSw.note == gesture.note && ! nextSw.byControl();
            const bool nextIsGestured =
                haveNxt && part.lead[nextIdx].artic != LeadArtic::Normal && nextSw.mapped()
                        && ((gesture.byControl() && nextSw.byControl()) || sameKeyNext);

            if (! nextIsGestured)
            {
                // And never later than the next note needs it. Restoring at
                // end + 1 is right when the next note is a way off and too late
                // when it is not.
                int at = end + 1;
                if (haveNxt)
                    at = std::min (at, std::max (end,
                             part.lead[nextIdx].tick - phraseLeadTicks - 1));

                selectArtic (sectionArtic, at);

                // Not when selectArtic just pressed it (keyswitch_with_cc): the
                // same key twice on one tick is a re-strike, not a release.
                if (sectionArtic.byControl() && sectionArtic.note >= 0 && gesture.note >= 0
                    && ! keyswitchWithControl)
                {
                    track.addNoteOn  (at, channel, sectionArtic.note, phraseVelocity);
                    track.addNoteOff (at + std::max (1, phraseBlipTicks), channel, sectionArtic.note);
                }
            }
        }
    }

    const int zoneSpan = chordHighest - chordLowest;

    // Collected first, emitted once they are all known - see below.
    struct Struck { int on, off, pitch, velocity; };
    std::vector<Struck> struck;

    for (const ChordIntent& c : part.chords)
    {
        if (c.durationTicks <= 0)
            continue;

        const int lowPc = ((chordLowest % 12) + 12) % 12;
        const int root  = chordLowest + ((((c.rootPc - lowPc) % 12) + 12) % 12);

        // Voice the triad inside the zone. A phrase instrument reads the chord
        // from these notes, so the third has to be there - it is the only way it
        // can know major from minor.
        std::vector<int> notes { root };
        if (c.thirdSemis >= 0)   notes.push_back (root + c.thirdSemis);
        notes.push_back (root + c.fifthSemis);
        if (c.seventhSemis >= 0) notes.push_back (root + c.seventhSemis);

        const int vel = velocityFor (c.accent, velocityMin, velocityMax);

        // Strum. Alternating direction, so consecutive chords do not all sweep
        // the same way, and the trailing notes slightly softer as a real pick
        // loses energy across the strings.
        std::vector<int> voiced;
        for (int n : notes)
        {
            while (n > chordHighest && zoneSpan >= 12) n -= 12;
            if (n >= chordLowest && n <= chordHighest) voiced.push_back (n);
        }
        if (voiced.empty())
            continue;

        std::sort (voiced.begin(), voiced.end());
        if (c.strumUp)
            std::reverse (voiced.begin(), voiced.end());

        for (size_t i = 0; i < voiced.size(); ++i)
        {
            const int offset = strumTicks * static_cast<int> (i);
            const int noteVel = clampInt (vel - static_cast<int> (i) * 4, 1, 127);

            struck.push_back ({ c.tick + offset, c.tick + offset + c.durationTicks, voiced[i], noteVel });
        }
    }

    // NEVER STRIKE A NOTE THAT IS STILL SOUNDING. The strum delays each later
    // string, so a chord's last notes ring a few ticks past its length; when
    // the next chord arrives on time and shares one of them, the new note
    // began while the old one was held, and the old one's note-off then
    // released it - a chord tone cut to a blip. Measured in the 2026-09-26
    // audit: 26 of them across five songs, mostly the blues, whose sevenths
    // and shuffle make shared tones common. So every note of a pitch now ends
    // no later than the next time that pitch is struck; a same-tick duplicate
    // is one note, not two.
    std::stable_sort (struck.begin(), struck.end(),
                      [] (const Struck& a, const Struck& b)
                      { return a.pitch != b.pitch ? a.pitch < b.pitch : a.on < b.on; });

    for (size_t i = 0; i < struck.size(); ++i)
    {
        Struck& n = struck[i];
        if (i + 1 < struck.size() && struck[i + 1].pitch == n.pitch)
        {
            if (struck[i + 1].on <= n.on)
            {
                n.off = n.on;               // a duplicate on the same tick: dropped below
                continue;
            }
            n.off = std::min (n.off, struck[i + 1].on);
        }
    }

    for (const Struck& n : struck)
    {
        if (n.off <= n.on)
            continue;
        track.addNoteOn  (n.on,  channel, n.pitch, n.velocity);
        track.addNoteOff (n.off, channel, n.pitch);
    }
}

void BassProfile::render (const std::vector<BassIntent>& intents,
                          MidiTrack& track,
                          const std::string& tuning) const
{
    const int lowest = lowestNoteFor (tuning);

    // A bass line is monophonic. One player, four strings, and never two notes
    // ringing at once - so a note has to stop before the next one starts.
    //
    // Around a tenth of the notes used to overlap the one before them, which on
    // a physically modelled instrument means two notes competing for the same
    // string and the earlier note's release cutting off the later one. Ending
    // each note where the next begins is what a bass player's hand does anyway.
    std::vector<int> ends (intents.size(), 0);
    for (size_t i = 0; i < intents.size(); ++i)
    {
        int end = intents[i].tick + std::max (1, intents[i].durationTicks);
        if (i + 1 < intents.size())
            end = std::min (end, intents[i + 1].tick);
        ends[i] = std::max (intents[i].tick + 1, end);
    }

    // Only re-send an articulation when it actually changes. Re-stating it on
    // every note floods the plugin and, on some instruments, retriggers.
    int lastArtic = -1;

    for (size_t idx = 0; idx < intents.size(); ++idx)
    {
        const BassIntent& b = intents[idx];
        // Fold anything below the instrument into range instead of clamping every
        // low note onto the same pitch, which would flatten a riff into a drone.
        int pitch = b.pitch;
        while (pitch < lowest)        pitch += 12;
        while (pitch > highestNote)   pitch -= 12;
        if (pitch < lowest) continue;             // range too narrow to place it

        // An unverified articulation map is a guess, and a guessed keyswitch or
        // controller can do far worse than nothing: MODO went completely silent
        // for whole songs because a CC nobody had checked was being sent as
        // though it were known. Notes are the safe part of a profile and
        // articulations are the risky part, so until the map is confirmed only
        // the notes go out. A plain bass line is a much better failure than no
        // bass at all.
        const int articIndex = articulationsVerified ? static_cast<int> (b.artic) : 0;

        // A latching switch only needs sending when it changes - restating it
        // on every note floods the instrument and can retrigger. A momentary
        // one is the opposite: it applies only while held, so every note that
        // wants it needs its own. Sending that one on change alone would give
        // the first ghost note its switch and leave the rest without.
        const ArticulationMapping mNow = articulation (b.artic);
        const bool sendArtic = articulationsVerified && mNow.defined
                             && (mNow.hold || articIndex != lastArtic);

        if (sendArtic)
        {
            const ArticulationMapping m = mNow;
            {
                if (m.hasCC)
                    track.addCC (std::max (0, b.tick - keyswitchLeadTicks), channel, m.cc, m.ccValue);

                if (m.hasKeyswitch)
                {
                    const int ksOn = std::max (0, b.tick - keyswitchLeadTicks);
                    track.addNoteOn (ksOn, channel, m.keyswitch, keyswitchVelocity);

                    // A latching switch only needs the press; a momentary one
                    // has to still be down while the note sounds, or it may as
                    // well not have been sent.
                    track.addNoteOff (m.hold ? ends[idx]
                                             : std::max (ksOn + 1, b.tick - 1),
                                      channel, m.keyswitch);
                }
            }
            lastArtic = articIndex;
        }

        const int vel = velocityFor (b.accent, velocityMin, velocityMax);

        track.addNoteOn  (b.tick, channel, pitch, vel);
        track.addNoteOff (ends[idx], channel, pitch);
    }
}

} // namespace gb
