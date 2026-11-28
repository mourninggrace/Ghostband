#include "PluginProcessor.h"
#include "PluginEditor.h"
#include "SecretStore.h"

#include "ghostband/Groove.h"
#include "ghostband/MidiFile.h"
#include "ghostband/Music.h"

#include <algorithm>
#include <cmath>

GhostbandProcessor::GhostbandProcessor()
    : AudioProcessor (BusesProperties()
                          .withInput  ("Input",  juce::AudioChannelSet::stereo(), true)
                          .withOutput ("Output", juce::AudioChannelSet::stereo(), true))
{
    // The built-in defaults are a General MIDI drum map and a generic bass, so
    // the plugin is useful even before it finds any profile files on disk.
    status.drumProfile = kit.name;
    status.bassProfile = bassProfile.name;

    // See songTempoParam.
    songTempoParam = new juce::AudioParameterFloat (juce::ParameterID { "songTempo", 1 }, "Song tempo",
                                                    juce::NormalisableRange<float> (kTempoParamLow, kTempoParamHigh, 0.01f),
                                                    120.0f);
    addParameter (songTempoParam);

    // Before any profile is loaded, so the first plan already gets whatever has
    // been taught on this machine.
    loadLearnedControls();

    loadBuiltInPlan();
}

const char* GhostbandProcessor::builtInPlanJson()
{
    // A full band, not a two-piece. It names the profiles that ship inside the
    // plugin bundle, so guitar and piano play out of the box - the previous
    // version named no profiles at all, which meant the default song could only
    // ever be drums and bass and looked exactly like guitar and piano being
    // broken.
    //
    // Bass is pinned to lock_kick and eighths rather than left on auto: at low
    // intensities auto can legitimately draw "roots", one note per bar, which
    // on a first listen reads as the bass dropping out.
    return R"GB({
      "title": "Ghostband Starter",
      "key": "E", "mode": "natural_minor", "bpm": 104,
      "style": "hard_rock", "bass_tuning": "standard", "play_style": "pick",
      "complexity": 0.55, "humanize": 0.55, "seed": 7, "ending": "cymbal_ring",

      "drum_profile":   "profiles/ssd5-terry-date.json",
      "bass_profile":   "profiles/modo-bass-2.json",
      "guitar_profile": "profiles/power-riffer.json",
      "piano_profile":  "profiles/virtual-pianist.json",

      "sections": [
        { "name": "intro",   "bars": 4, "intensity": 0.30, "chords": ["Em"],
          "plays": "drums+bass", "bass": "lock_kick" },
        { "name": "verse1",  "bars": 8, "intensity": 0.45, "chords": ["Em","Em","C","D"],
          "plays": "drums+bass+guitar", "bass": "lock_kick", "guitar": "muted" },
        { "name": "chorus1", "bars": 8, "intensity": 0.85, "chords": ["C","G","D","Em"],
          "bass": "eighths", "guitar": "open", "piano": "open" },
        { "name": "verse2",  "bars": 8, "intensity": 0.50, "chords": ["Em","Em","C","D"],
          "plays": "drums+bass+guitar", "bass": "lock_kick", "guitar": "muted" },
        { "name": "chorus2", "bars": 8, "intensity": 0.88, "chords": ["C","G","D","Em"],
          "bass": "eighths", "guitar": "open", "piano": "open" },
        { "name": "bridge",  "bars": 8, "intensity": 0.35, "chords": ["Am","Am","C","D"],
          "feel": "half_time", "bass": "lock_kick", "fill": "big",
          "plays": "drums+bass+piano", "piano": "sparse" },
        { "name": "solo",    "bars": 8, "intensity": 0.80, "chords": ["Em","C","G","D"],
          "bass": "eighths", "guitar": "driving", "piano": "driving" },
        { "name": "ending",  "bars": 4, "intensity": 0.70, "chords": ["C","D","Em","Em"],
          "bass": "lock_kick", "fill": "none", "guitar": "open", "piano": "open" }
      ]
    })GB";
}

bool GhostbandProcessor::planIsBuiltIn() const
{
    const juce::ScopedLock sl (stateLock);
    return ! planFile.existsAsFile();
}

void GhostbandProcessor::loadBuiltInPlan()
{
    gb::SongPlan loaded;
    std::string error;

    if (gb::SongPlan::parse (builtInPlanJson(), "built-in plan", loaded, error))
    {
        const juce::ScopedLock sl (stateLock);
        plan     = loaded;
        planFile = juce::File();
        complexity.store (plan.complexity);
        humanize.store   (plan.humanize);
        fills.store      (plan.fills);
        intuition.store  (plan.intuition);
        seed.store       (static_cast<int> (plan.seed));

        // This was missing, and it is why the built-in song had no guitar or
        // piano: without it the profiles are never loaded, so the parts are
        // never enabled and calibration has nothing to show for them either.
        juce::String profileError;
        resolveProfiles (profileError);
        status.message = profileError;
    }
    else
    {
        jassertfalse;   // the built-in plan is compiled in; it must always parse
        const juce::ScopedLock sl (stateLock);
        status.message = juce::String (error);
        return;
    }

    regenerate();
}

GhostbandProcessor::~GhostbandProcessor()
{
    dropoutWriter.reset();

    // A request in flight when the host closes. The job cancels its own
    // socket and stops - it is never killed mid-read, and it never calls back
    // into a processor that is being destroyed.
    plannerJob.reset();
}

void GhostbandProcessor::prepareToPlay (double, int)
{
    // A fresh start: the gap since the last block before a stop is not a dropout.
    lastBlockStartTicks = 0;
    if (dropoutWriter == nullptr && juce::MessageManager::getInstanceWithoutCreating() != nullptr)
        dropoutWriter = std::make_unique<DropoutWriter> (*this);
}

void GhostbandProcessor::checkForDropout (juce::int64 blockStart, int numSamples) noexcept
{
    const double sr = getSampleRate();
    if (lastBlockStartTicks != 0 && lastBlockExpectedMs > 0.0)
    {
        const double gapMs = (double) (blockStart - lastBlockStartTicks) * 1000.0
                           / (double) juce::Time::getHighResolutionTicksPerSecond();
        // Late by most of a buffer AND by more than a few ms: ordinary
        // scheduling jitter is neither. Over two seconds is a host that stopped
        // calling (a rackspace switch, a modal dialog), not a glitch.
        if (gapMs > lastBlockExpectedMs * 1.8 && gapMs - lastBlockExpectedMs > 3.0 && gapMs < 2000.0)
        {
            const juce::uint32 w = dropoutWritten.load (std::memory_order_relaxed);
            if (w - dropoutTaken.load (std::memory_order_acquire) < kDropoutSlots)
            {
                Dropout& d   = dropoutSlots[w % kDropoutSlots];
                d.wallMs     = juce::Time::currentTimeMillis();
                d.gapMs      = (float) gapMs;
                d.expectedMs = (float) lastBlockExpectedMs;
                d.ourMs      = (float) ((double) lastBlockCostTicks * 1000.0
                                        / (double) juce::Time::getHighResolutionTicksPerSecond());
                d.playing    = transportRunning.load (std::memory_order_relaxed);
                d.bar        = playbackTick.load (std::memory_order_relaxed) / std::max (1, barTicksForUi.load (std::memory_order_relaxed)) + 1;
                dropoutWritten.store (w + 1, std::memory_order_release);
            }
        }
    }
    lastBlockStartTicks = blockStart;
    lastBlockExpectedMs = sr > 0.0 ? numSamples * 1000.0 / sr : 0.0;
}

void GhostbandProcessor::writeDropouts()
{
    const juce::uint32 w = dropoutWritten.load (std::memory_order_acquire);
    juce::uint32 r = dropoutTaken.load (std::memory_order_relaxed);
    for (; r != w; ++r)
    {
        const Dropout d = dropoutSlots[r % kDropoutSlots];
        logChange ("AUDIO DROPOUT  the host's next buffer came " + juce::String (d.gapMs, 1)
                   + " ms after the last (one buffer is " + juce::String (d.expectedMs, 1)
                   + " ms); Ghostband's own work on the buffer before: " + juce::String (d.ourMs, 2)
                   + " ms" + (d.ourMs > d.expectedMs * 0.5f ? "  <- GHOSTBAND WAS SLOW" : "  (not Ghostband)")
                   + (d.playing ? "   bar " + juce::String (d.bar) : "   stopped")
                   + "   at " + juce::Time (d.wallMs).formatted ("%H:%M:%S"));
        ++dropoutsLogged;
    }
    dropoutTaken.store (r, std::memory_order_release);
}
void GhostbandProcessor::releaseResources() {}

// The preset songs ship inside the plugin, so Load plan opens on them rather
// than on an empty Documents folder. Falls back to Documents if the bundle was
// installed without them.
GhostbandProcessor::SongFeel GhostbandProcessor::getSongFeel() const
{
    const juce::ScopedLock sl (stateLock);
    return { plan.complexity, plan.humanize, plan.fills, plan.intuition };
}

double GhostbandProcessor::getPlanBpm() const
{
    const juce::ScopedLock sl (stateLock);
    return plan.bpm > 0.0 ? plan.bpm : 120.0;
}

juce::File GhostbandProcessor::bundledPlansFolder() const
{
    const juce::File plans =
        juce::File::getSpecialLocation (juce::File::currentExecutableFile)
            .getParentDirectory()
            .getParentDirectory()
            .getChildFile ("Resources")
            .getChildFile ("plans");

    return plans.isDirectory()
             ? plans
             : juce::File::getSpecialLocation (juce::File::userDocumentsDirectory);
}

// Where songs you write go, kept away from the ones that ship.
//
// Save as... used to open on whatever song was loaded, so starting from a
// preset put the save dialog inside the installed bundle - under Program Files,
// where writing needs elevation and where the next install has to be careful
// not to sweep the file away again. Songs of your own belong somewhere they are
// yours, and somewhere an installer never looks.
juce::File GhostbandProcessor::userSongsFolder()
{
    const juce::File dir =
        juce::File::getSpecialLocation (juce::File::userDocumentsDirectory)
            .getChildFile ("Ghostband")
            .getChildFile ("Songs");

    dir.createDirectory();
    return dir;
}

// Whether the loaded song is one that shipped inside the bundle. Saving over
// one of those is not a thing to attempt and fail at: it is a thing to turn
// into Save as..., pointed at the folder above.
bool GhostbandProcessor::planIsFactory() const
{
    // Deliberately NOT bundledPlansFolder(). That falls back to Documents when
    // there is no bundle - which is right for "where should Load plan open" and
    // catastrophic here, because your own songs live under Documents too. Asked
    // through the fallback, "is this a factory song" answers yes for every song
    // you have ever written, and Save silently turns into Save as... forever.
    const juce::File plans =
        juce::File::getSpecialLocation (juce::File::currentExecutableFile)
            .getParentDirectory()
            .getParentDirectory()
            .getChildFile ("Resources")
            .getChildFile ("plans");

    if (! plans.isDirectory())
        return false;

    const juce::File file = getPlanFile();
    return file.existsAsFile() && file.isAChildOf (plans);
}

bool GhostbandProcessor::isBusesLayoutSupported (const BusesLayout& layouts) const
{
    const auto out = layouts.getMainOutputChannelSet();
    const auto in  = layouts.getMainInputChannelSet();

    if (out != juce::AudioChannelSet::mono() && out != juce::AudioChannelSet::stereo())
        return false;

    return in == out || in.isDisabled();
}

//==============================================================================

bool GhostbandProcessor::resolveProfiles (juce::String& error)
{
    // Profile paths in a plan are written relative to the plan itself, which is
    // how they stay portable. Fall back to the raw path, then to the built-in
    // defaults, so a missing file degrades instead of breaking.
    const juce::File base = planFile.existsAsFile() ? planFile.getParentDirectory()
                                                    : juce::File();

    // Profiles are installed inside the plugin bundle, so the built-in plan can
    // name real ones and still work on a machine that has no copy of this
    // repository. currentExecutableFile is the plugin's own binary, not the
    // host's.
    const juce::File bundleResources =
        juce::File::getSpecialLocation (juce::File::currentExecutableFile)
            .getParentDirectory()          // .../Contents/x86_64-win
            .getParentDirectory()          // .../Contents
            .getChildFile ("Resources");

    auto resolve = [&base, &bundleResources] (const std::string& p) -> juce::String
    {
        // Never reach for another machine because a song file said to (S-2).
        if (gb::isNetworkPath (p))
            return {};

        const juce::String path (p);

        if (base != juce::File())
        {
            // Plans live in plans/ and profiles in profiles/, so a plan naturally
            // writes "profiles/ssd5.json" - a path relative to the project root
            // rather than to itself. Try the plan's own folder first, then its
            // parent, which covers that layout without anyone having to think
            // about it.
            const juce::File candidates[] = { base.getChildFile (path),
                                              base.getParentDirectory().getChildFile (path) };
            for (const juce::File& c : candidates)
                if (c.existsAsFile()) return c.getFullPathName();
        }

        const juce::File bundled = bundleResources.getChildFile (path);
        if (bundled.existsAsFile()) return bundled.getFullPathName();

        const juce::File direct (path);
        if (direct.existsAsFile()) return direct.getFullPathName();
        return {};
    };

    error.clear();

    const juce::String drumPath = resolve (plan.drumProfile);
    if (drumPath.isNotEmpty())
    {
        gb::DrumProfile loaded;
        std::string e;
        if (gb::DrumProfile::load (drumPath.toStdString(), loaded, e))
            kit = loaded;
        else
            error = juce::String (e);
    }

    const juce::String bassPath = resolve (plan.bassProfile);
    if (bassPath.isNotEmpty())
    {
        gb::BassProfile loaded;
        std::string e;
        if (gb::BassProfile::load (bassPath.toStdString(), loaded, e))
            bassProfile = loaded;
        else if (error.isEmpty())
            error = juce::String (e);
    }

    // Guitar and piano are opt-in. A plan that names no profile has no such
    // part, and the flags below are what stop it being generated at all.
    haveGuitar = false;
    havePiano  = false;

    // A named profile that cannot be found falls back to the generic defaults
    // rather than dropping the part. Silently removing an instrument the song
    // asked for is indistinguishable from the feature being broken - which is
    // exactly how it was reported.
    auto loadPhrase = [&resolve, &error] (const std::string& named, int channel,
                                          gb::PhraseProfile& target, bool& present)
    {
        present = false;
        if (named.empty())
            return;

        const juce::String path = resolve (named);
        gb::PhraseProfile loaded;
        std::string e;

        if (path.isNotEmpty() && gb::PhraseProfile::load (path.toStdString(), loaded, e))
        {
            target = loaded;
            present = true;
            return;
        }

        target = gb::PhraseProfile();
        target.channel = channel;
        target.name    = "generic (profile not found)";
        target.needsVerification = true;
        target.verificationNote  = "Could not find " + named + " - playing plain chords.";
        present = true;

        if (error.isEmpty())
            error = "Using generic settings: " + juce::String (named) + " was not found.";
    };

    loadPhrase (plan.guitarProfile,  channelGuitar.load(),  guitarProfile,  haveGuitar);
    loadPhrase (plan.guitarQuietProfile, 12, guitarQuietProfile, haveGuitarQuiet);
    haveGuitarQuiet = haveGuitarQuiet && haveGuitar;
    loadPhrase (plan.guitarPatternProfile, 14, guitarPatternProfile, haveGuitarPattern);
    haveGuitarPattern = haveGuitarPattern && haveGuitar;
    loadPhrase (plan.guitar2Profile, channelGuitar2.load(), guitar2Profile, haveGuitar2);
    loadPhrase (plan.pianoProfile,   channelPiano.load(),   pianoProfile,   havePiano);

    // The channel follows the INSTRUMENT, not the part it is filling.
    //
    // It used to be taken from the slot, so loading Shreddage as a song's only
    // guitar sent Shreddage's notes and Shreddage's articulation keyswitches to
    // whatever was on the guitar slot's channel - IRON 2 - which played the
    // handful that happened to fall inside its range and dropped the rest. The
    // rack has one constrainer per plugin; a plugin's channel does not change
    // because a song gave it a different job.
    //
    // The profile's own channel is the default, and a channel set in Settings
    // is remembered against the instrument, exactly as its taught controls are.
    const auto channelFor = [this] (const std::string& instrument, const std::string& id,
                                    int declared)
    {
        const std::string key = instrumentKeyFor (instrument, id);
        const auto found = learnedChannels.find (key);
        return juce::jlimit (1, 16, found != learnedChannels.end() ? found->second : declared);
    };

    kit.channel         = channelFor (kit.instrument,         kit.id,         kit.channel);
    bassProfile.channel = channelFor (bassProfile.instrument, bassProfile.id, bassProfile.channel);
    // Taught mappings override whatever the profile files carry.
    mergeLearnedControls (kit.controls,            kit.instrument,            kit.id);
    mergeLearnedControls (bassProfile.controls,    bassProfile.instrument,    bassProfile.id);
    if (haveGuitar)  mergeLearnedControls (guitarProfile.controls,  guitarProfile.instrument,  guitarProfile.id);
    if (haveGuitarQuiet) mergeLearnedControls (guitarQuietProfile.controls, guitarQuietProfile.instrument, guitarQuietProfile.id);
    if (haveGuitarPattern) mergeLearnedControls (guitarPatternProfile.controls, guitarPatternProfile.instrument, guitarPatternProfile.id);
    if (haveGuitar2) mergeLearnedControls (guitar2Profile.controls, guitar2Profile.instrument, guitar2Profile.id);
    if (havePiano)   mergeLearnedControls (pianoProfile.controls,   pianoProfile.instrument,   pianoProfile.id);

    guitarProfile.channel  = channelFor (guitarProfile.instrument,  guitarProfile.id,  guitarProfile.channel);
    guitarQuietProfile.channel = channelFor (guitarQuietProfile.instrument, guitarQuietProfile.id, guitarQuietProfile.channel);
    guitarPatternProfile.channel = channelFor (guitarPatternProfile.instrument, guitarPatternProfile.id, guitarPatternProfile.channel);
    guitar2Profile.channel = channelFor (guitar2Profile.instrument, guitar2Profile.id, guitar2Profile.channel);
    pianoProfile.channel   = channelFor (pianoProfile.instrument,   pianoProfile.id,   pianoProfile.channel);

    // Two instruments on one channel is a doubling nobody asked for, and the
    // pair that collides is exactly the pair a twin-guitar song uses. Move the
    // second one rather than letting both play every note the other does.
    if (haveGuitar && haveGuitar2 && guitar2Profile.channel == guitarProfile.channel)
    {
        int wanted = 11;
        const auto taken = [&] (int c)
        {
            return c == guitarProfile.channel || c == kit.channel || c == bassProfile.channel
                || (havePiano && c == pianoProfile.channel);
        };
        while (wanted <= 16 && taken (wanted)) ++wanted;
        if (wanted <= 16)
            guitar2Profile.channel = wanted;
    }

    // The same for guitar 1's second and third instruments (audit B-6,
    // 2026-11-28): MINDst Drums and Guitar Strum were both on channel 12, so
    // after SwitchDrums mndst every song put drum hits and acoustic strokes on
    // one wire. Whichever of them lands on a channel another part already has
    // moves to the first free one (12 up, then the low ones).
    {
        const auto taken = [&] (int c, const gb::PhraseProfile* self)
        {
            return c == kit.channel || c == bassProfile.channel
                || (haveGuitar && c == guitarProfile.channel)
                || (haveGuitar2 && c == guitar2Profile.channel)
                || (havePiano && c == pianoProfile.channel)
                || (haveGuitarQuiet && self != &guitarQuietProfile && c == guitarQuietProfile.channel)
                || (haveGuitarPattern && self != &guitarPatternProfile && c == guitarPatternProfile.channel);
        };
        const auto settle = [&] (gb::PhraseProfile& p, bool present)
        {
            if (! present || ! taken (p.channel, &p)) return;
            static const int order[] = { 12, 13, 14, 15, 16, 9, 8, 7, 6, 5, 4 };
            for (int c : order)
                if (! taken (c, &p)) { p.channel = c; return; }
        };
        settle (guitarQuietProfile, haveGuitarQuiet);
        settle (guitarPatternProfile, haveGuitarPattern);
    }

    // The Settings boxes show what the instruments are actually on.
    channelDrums.store   (kit.channel);
    channelBass.store    (bassProfile.channel);
    if (haveGuitar)  channelGuitar.store  (guitarProfile.channel);
    if (haveGuitar2) channelGuitar2.store (guitar2Profile.channel);
    if (havePiano)   channelPiano.store   (pianoProfile.channel);

    return error.isEmpty();
}

//==============================================================================
// See the note in the header. Plain statics rather than per-instance state: two
// editors open at once would pool their totals, which can only ever make
// Ghostband look BUSIER than it was - and a diagnostic whose bias points at
// blaming ourselves is the safe way round for it to be wrong.
double      gbdiag::Work::total     = 0.0;
double      gbdiag::Work::worst     = 0.0;
const char* gbdiag::Work::worstName = "-";

void gbdiag::Work::add (const char* name, double ms)
{
    total += ms;
    if (ms > worst) { worst = ms; worstName = name; }
}

void gbdiag::Work::reset()
{
    total = 0.0;
    worst = 0.0;
    worstName = "-";
}

gbdiag::Scope::Scope (const char* n)
    : name (n),
      counting (juce::MessageManager::existsAndIsCurrentThread())
{
    if (counting)
        start = juce::Time::getMillisecondCounterHiRes();
}

gbdiag::Scope::~Scope()
{
    if (counting)
    {
        const double ms = juce::Time::getMillisecondCounterHiRes() - start;
        Work::add (name, ms);
        if (Profile::on)
            Profile::add (name, ms);
    }
}

bool gbdiag::Profile::on = false;
std::map<std::string, std::pair<double, int>> gbdiag::Profile::totals;

void gbdiag::Profile::add (const char* name, double ms)
{
    auto& t = totals[name];
    t.first += ms;
    ++t.second;
}

//==============================================================================
// Remember where we were BEFORE anything moves, so one press can be taken back.
// Stored as the song's own text for the same reason a take is: the key, the
// tempo, the style and the chords all live in the plan, and a handful of loose
// numbers would restore the dials over a different song.
//
// Shared by the dice and the planner: both replace the whole song, and both
// deserve exactly one step back.
bool GhostbandProcessor::rememberForUndo()
{
    const juce::ScopedLock sl (stateLock);
    if (plan.sections.empty())
        return false;

    gb::SongPlan asPlayed = plan;
    asPlayed.complexity = complexity.load();
    asPlayed.humanize   = humanize.load();
    asPlayed.fills      = fills.load();
    asPlayed.intuition  = intuition.load();
    asPlayed.seed       = static_cast<unsigned> (std::max (1, seed.load()));

    diceUndoJson       = juce::String (asPlayed.toJson());
    diceUndoSeed       = seed.load();
    diceUndoComplexity = complexity.load();
    diceUndoHumanize   = humanize.load();
    diceUndoFills      = fills.load();
    diceUndoIntuition  = intuition.load();
    diceUndoFile       = planFile;
    return true;
}

//==============================================================================
// THE PLANNER'S KEY.

static juce::File& plannerKeyOverride()
{
    static juce::File f;
    return f;
}

void GhostbandProcessor::setPlannerKeyFileForTesting (const juce::File& f)
{
    plannerKeyOverride() = f;
}

juce::File GhostbandProcessor::plannerKeyFile()
{
    if (plannerKeyOverride() != juce::File())
        return plannerKeyOverride();

    return changeLogFile().getSiblingFile ("planner-key.bin");
}

static void deleteUnreadableKeyCopies();   // below, with clearPlannerKey

bool GhostbandProcessor::setPlannerKey (const juce::String& key)
{
    std::string plain = key.trim().toStdString();

    // The copy of the key made here is wiped on every way out.
    struct Wipe { std::string& s; ~Wipe() { std::fill (s.begin(), s.end(), '\0'); } } wipe { plain };

    if (plain.empty())
        return false;

    // A key is one run of visible characters. Anything else inside it - a space,
    // a tab, an embedded CR/LF from a bad paste - would be sent as part of the
    // x-api-key header, where a line break adds headers of its own to the request
    // (audit S-5, 2026-11-28). Refused here, before it is ever stored.
    for (const char c : plain)
        if (static_cast<unsigned char> (c) <= 0x20 || static_cast<unsigned char> (c) == 0x7f)
            return false;

    std::string cipher;
    if (! gbsecret::protect (plain, cipher))
        return false;

    const juce::File f = plannerKeyFile();
    f.getParentDirectory().createDirectory();

    if (! f.replaceWithData (cipher.data(), cipher.size()))
        return false;

    // That a key was set, never what it was.
    ++plannerKeyGeneration;
    deleteUnreadableKeyCopies();
    logChange ("planner key saved");
    return true;
}

// The copies readPlannerKey keeps of a key file Windows refused (diagnostic
// evidence). They are encrypted copies of the REAL key, and the ones kept
// during the 2026-09 entropy bug decrypt fine today - so "Remove key" that left
// them behind removed nothing (audit S-3, 2026-11-28). Gone with the key, and
// gone when a new key replaces it: the evidence is about a key that no longer exists.
static void deleteUnreadableKeyCopies()
{
    const juce::File dir = GhostbandProcessor::plannerKeyFile().getParentDirectory();
    for (const juce::File& k : dir.findChildFiles (juce::File::findFiles, false, "planner-key-unreadable-*.bin"))
        k.deleteFile();
}

void GhostbandProcessor::clearPlannerKey()
{
    ++plannerKeyGeneration;
    deleteUnreadableKeyCopies();
    if (plannerKeyFile().deleteFile())
        logChange ("planner key removed");
}

bool GhostbandProcessor::hasPlannerKey() const
{
    return plannerKeyFile().existsAsFile() && plannerKeyFile().getSize() > 0;
}

static juce::File plannerSettingsFile()
{
    return GhostbandProcessor::plannerKeyFile().getSiblingFile ("planner-settings.json");
}

gb::PlannerSettings GhostbandProcessor::getPlannerSettings() const
{
    gb::PlannerSettings s;
    const juce::var v = juce::JSON::parse (plannerSettingsFile().loadFileAsString());

    const std::string model  = v.getProperty ("model",  "").toString().toStdString();
    const std::string effort = v.getProperty ("effort", "").toString().toStdString();

    if (gb::findPlannerModel (model) != nullptr)
        s.model = model;

    for (const std::string& e : gb::plannerEfforts())
        if (e == effort)
            s.effort = effort;

    return s;
}

static void writePlannerSettings (const gb::PlannerSettings& s)
{
    auto* o = new juce::DynamicObject();
    o->setProperty ("model",  juce::String (s.model));
    o->setProperty ("effort", juce::String (s.effort));

    const juce::File f = plannerSettingsFile();
    f.getParentDirectory().createDirectory();
    f.replaceWithText (juce::JSON::toString (juce::var (o)));
}

void GhostbandProcessor::setPlannerModel (const juce::String& id)
{
    gb::PlannerSettings s = getPlannerSettings();
    if (gb::findPlannerModel (id.toStdString()) == nullptr || s.model == id.toStdString())
        return;

    s.model = id.toStdString();
    writePlannerSettings (s);
    logChange ("planner model   " + id);
}

void GhostbandProcessor::setPlannerEffort (const juce::String& effort)
{
    gb::PlannerSettings s = getPlannerSettings();
    bool known = false;
    for (const std::string& e : gb::plannerEfforts())
        known = known || e == effort.toStdString();

    if (! known || s.effort == effort.toStdString())
        return;

    s.effort = effort.toStdString();
    writePlannerSettings (s);
    logChange ("planner effort   " + effort);
}

// WHAT A SONG COSTS, MEASURED WHERE IT CAN BE.
//
// Songs written at the chosen model AND effort are priced from their own token
// counts, averaged. Where there are none yet, every song written here is
// scaled to the chosen effort and priced at the chosen model - and the line says
// "roughly", because that part is an estimate.
//
// The scaling applies to OUTPUT only (effort is how much the model thinks and
// writes; the question sent is the same). Anchored on medium, where this
// owner's real songs are. Low and high come from Anthropic's published runs
// (medium at 70-85% of high's cost; low a third to a half below high); xhigh and
// max are NOT published for this - they are extrapolated and labelled rough.
// Songs logged before 2026-09-26 carry no effort and were all written at medium.
static double outputScaleForEffort (const juce::String& effort)
{
    if (effort == "low")   return 0.75;
    if (effort == "high")  return 1.3;
    if (effort == "xhigh") return 1.7;
    if (effort == "max")   return 2.2;
    return 1.0;   // medium
}

juce::String GhostbandProcessor::plannerCostEstimate() const
{
    const gb::PlannerSettings s = getPlannerSettings();
    const gb::PlannerModel* m = gb::findPlannerModel (s.model);
    if (m == nullptr)
        return {};

    const juce::String effort (s.effort);

    auto money = [] (double dollars)
    {
        return dollars < 1.0 ? juce::String (juce::jmax (1, juce::roundToInt (dollars * 100.0))) + juce::String::fromUTF8 ("\xc2\xa2")
                             : "$" + juce::String (dollars, 2);
    };
    auto price = [m] (double in, double out)
    {
        return in / 1.0e6 * m->inPerMillion + out / 1.0e6 * m->outPerMillion;
    };

    const juce::String rates = "$" + juce::String (m->inPerMillion, 0) + " in / $"
                             + juce::String (m->outPerMillion, 0) + " out per million tokens";

    juce::StringArray lines;
    lines.addLines (changeLogFile().loadFileAsString());

    double sameIn = 0.0, sameOut = 0.0, allIn = 0.0, allOutAtMedium = 0.0;
    int same = 0, all = 0;

    for (const juce::String& line : lines)
    {
        if (! line.contains ("song written by the planner") || ! line.contains (" in / "))
            continue;

        // "(claude-opus-5-5, high, 3588 in / 2261 out)" - or, before efforts were
        // logged, "(claude-opus-5-5, 3588 in / 2261 out)", which was medium.
        const juce::String inside = line.fromLastOccurrenceOf ("(", false, false)
                                        .upToLastOccurrenceOf (")", false, false);
        juce::StringArray parts;
        parts.addTokens (inside, ",", {});
        parts.trim();
        if (parts.size() < 2)
            continue;

        const juce::String counts  = parts[parts.size() - 1];                 // "3588 in / 2261 out"
        const juce::String model   = parts[0];
        const juce::String written = parts.size() >= 3 ? parts[1] : juce::String ("medium");

        const int in  = counts.upToFirstOccurrenceOf (" in", false, false).trim().getIntValue();
        const int out = counts.fromFirstOccurrenceOf ("/ ", false, false)
                              .upToFirstOccurrenceOf (" out", false, false).trim().getIntValue();
        if (in <= 0 || out <= 0)
            continue;

        ++all;
        allIn += in;
        allOutAtMedium += out / outputScaleForEffort (written);

        if (model == juce::String (s.model) && written == effort)
        {
            ++same;
            sameIn += in;
            sameOut += out;
        }
    }

    if (all == 0)
        return rates + ". Write a song to see what one costs.";

    if (same > 0)
        return "about " + money (price (sameIn / same, sameOut / same)) + " a song, from "
             + juce::String (same) + (same == 1 ? " song" : " songs") + " written here at this model and effort.";

    const double estimate = price (allIn / all, allOutAtMedium / all * outputScaleForEffort (effort));
    return "roughly " + money (estimate) + " a song. Estimated: no song written with this model at "
         + effort + " effort yet.";
}

void GhostbandProcessor::logChangeStatic (const juce::String& what)
{
    const juce::File log = changeLogFile();
    log.getParentDirectory().createDirectory();
    log.appendText (juce::Time::getCurrentTime().formatted ("%Y-%m-%d %H:%M:%S") + "  " + what + "\n");
}

static bool readPlannerKey (std::string& key)
{
    juce::MemoryBlock mb;
    if (! GhostbandProcessor::plannerKeyFile().loadFileAsData (mb) || mb.getSize() == 0)
        return false;

    const std::string cipher (static_cast<const char*> (mb.getData()), mb.getSize());
    if (gbsecret::unprotect (cipher, key) && ! key.empty())
        return true;

    // WHY, ON THE RECORD. A key saved on 2026-09-24 was refused by Windows two
    // days later and re-saving it replaced the evidence. So the refused file is
    // kept beside the key (once per refusal, dated) and Windows' error code is
    // logged - never the key, which this code does not have.
    const juce::File f = GhostbandProcessor::plannerKeyFile();
    juce::File keep;
    for (const juce::File& k : f.getParentDirectory().findChildFiles (juce::File::findFiles, false,
                                                                       "planner-key-unreadable-*.bin"))
        if (k.hasIdenticalContentTo (f))
            keep = k;                       // this file is already on record; one copy is enough

    if (keep == juce::File())
    {
        keep = f.getSiblingFile ("planner-key-unreadable-"
                                 + juce::Time::getCurrentTime().formatted ("%Y%m%d-%H%M%S") + ".bin");
        f.copyFileTo (keep);
    }
    GhostbandProcessor::logChangeStatic ("planner key could not be read   Windows error "
                                         + juce::String ((juce::int64) gbsecret::lastError())
                                         + ", file kept as " + keep.getFileName());
    return false;
}

bool GhostbandProcessor::plannerKeyReadable() const
{
    std::string key;
    const bool ok = readPlannerKey (key);
    std::fill (key.begin(), key.end(), '\0');
    return ok;
}

//==============================================================================
static juce::File& userSongsOverride()
{
    static juce::File f;
    return f;
}

void GhostbandProcessor::setUserSongsFolderForTesting (const juce::File& f)
{
    userSongsOverride() = f;
}

juce::File GhostbandProcessor::mySongsFolder()
{
    return userSongsOverride() != juce::File() ? userSongsOverride() : userSongsFolder();
}

juce::File GhostbandProcessor::writtenSongsFolder()
{
    const juce::File base = userSongsOverride() != juce::File() ? userSongsOverride()
                                                                  : userSongsFolder();
    const juce::File dir = base.getChildFile ("Written");
    dir.createDirectory();
    return dir;
}

//==============================================================================
// THE JOB. One request, on its own thread.
//
// It holds the key only as long as the request does, it can be cancelled from
// the message thread mid-read, and it reports back through a weak reference -
// so a host closing with a request in flight neither waits five minutes nor
// calls into a processor that no longer exists.
class GhostbandProcessor::PlannerJob : public juce::Thread
{
public:
    PlannerJob (GhostbandProcessor& p, gb::PlannerRequest r, std::string k, juce::String asked)
        : juce::Thread ("Ghostband planner"),
          owner (&p), request (std::move (r)), key (std::move (k)), asked (std::move (asked))
    {
    }

    ~PlannerJob() override
    {
        signalThreadShouldExit();
        {
            const juce::ScopedLock sl (streamLock);
            if (stream != nullptr)
                stream->cancel();
        }
        stopThread (10000);
        wipeKey();
    }

    void run() override
    {
        juce::String headers;
        for (const auto& h : request.headers)
            headers << juce::String (h.first) << ": " << juce::String (h.second) << "\r\n";

        // The one place the key is ever written anywhere: this header.
        headers << "x-api-key: " << juce::String (key) << "\r\n";
        wipeKey();

        juce::URL url (juce::String (request.url));
        url = url.withPOSTData (juce::MemoryBlock (request.body.data(), request.body.size()));

        auto web = std::make_unique<juce::WebInputStream> (url, true);
        web->withExtraHeaders (headers)
            .withCustomRequestCommand ("POST")
            // Ten minutes. A chart at max effort thinks before it writes, and
            // on Windows this also sets the RECEIVE timeout - too short, and a
            // slow but healthy answer is cut off and reported as a failure.
            // (Five until effort became choosable on 2026-09-26.)
            .withConnectionTimeout (600000)
            .withNumRedirectsToFollow (0);

        {
            const juce::ScopedLock sl (streamLock);
            stream = web.get();
        }

        int status = 0;
        std::string body;

        if (! threadShouldExit() && web->connect (nullptr))
        {
            status = web->getStatusCode();
            body   = web->readEntireStreamAsString().toStdString();
        }

        {
            const juce::ScopedLock sl (streamLock);
            stream = nullptr;
        }

        if (threadShouldExit())
            return;

        const gb::PlannerResult result = gb::parsePlannerResponse (status, body);

        juce::WeakReference<GhostbandProcessor> safe (owner);
        const juce::String askedFor = asked;

        juce::MessageManager::callAsync ([safe, result, askedFor]
        {
            if (auto* p = safe.get())
                p->plannerFinished (result, askedFor);
        });
    }

private:
    void wipeKey()
    {
        std::fill (key.begin(), key.end(), '\0');
        key.clear();
    }

    GhostbandProcessor* owner;
    gb::PlannerRequest  request;
    std::string         key;
    juce::String        asked;

    juce::CriticalSection streamLock;
    juce::WebInputStream* stream = nullptr;
};

//==============================================================================
gb::PlannerBrief GhostbandProcessor::makePlannerBrief (const juce::String& requestText) const
{
    gb::PlannerBrief brief;
    brief.request = requestText.trim().toStdString();
    {
        const juce::ScopedLock sl (stateLock);

        gb::SongPlan asPlayed = plan;
        asPlayed.complexity = complexity.load();
        asPlayed.humanize   = humanize.load();
        asPlayed.fills      = fills.load();
        asPlayed.intuition  = intuition.load();

        // NOT THE PROFILE PATHS. A plan names its instrument profiles by full
        // file path - C:\Users\<name>\... for anything taught or copied in - and
        // this text goes to Anthropic. The model has no use for where a driver
        // file lives, the merge takes the rig from the song on screen and not
        // from anything the model writes, and a person's Windows username is
        // not the model's business. Found while writing the manual's account of
        // what is sent, which is the only reason it did not ship.
        asPlayed.drumProfile.clear();
        asPlayed.bassProfile.clear();
        asPlayed.guitarProfile.clear();
        asPlayed.guitar2Profile.clear();
        asPlayed.pianoProfile.clear();
        asPlayed.guitarQuietProfile.clear();     // every profile path, not only the first five
        asPlayed.guitarPatternProfile.clear();

        brief.currentPlanJson = asPlayed.toJson();
        brief.hasGuitar  = haveGuitar;
        brief.hasGuitar2 = haveGuitar2;
        brief.hasPiano   = havePiano;
    }

    return brief;
}

bool GhostbandProcessor::writeSong (const juce::String& requestText, juce::String& whyNot)
{
    GB_WORK ("write song");

    if (requestText.trim().isEmpty())
    {
        whyNot = "Say what you want first - a style, a mood, a length.";
        return false;
    }

    {
        const juce::ScopedLock sl (plannerLock);
        if (plannerStatus.busy)
        {
            whyNot = "Already writing one.";
            return false;
        }
    }

    // THE KEY IS CHECKED BEFORE ANY NETWORK IS TOUCHED. No key, no request -
    // not a request that fails at Anthropic's end.
    std::string key;
    if (! readPlannerKey (key))
    {
        whyNot = hasPlannerKey()
                   ? "The saved key could not be read on this Windows account. Enter it again in Settings."
                   : "Add an Anthropic API key in Settings to write songs.";
        return false;
    }

    const gb::PlannerBrief brief = makePlannerBrief (requestText);

    const gb::PlannerSettings settingsNow = getPlannerSettings();
    writingWithEffort = juce::String (settingsNow.effort);   // for the log line when it lands
    const gb::PlannerRequest request = gb::buildPlannerRequest (brief, settingsNow);

    // The previous job is finished (busy was false) - releasing it joins a
    // thread that has already returned.
    plannerJob.reset();
    plannerJob = std::make_unique<PlannerJob> (*this, request, std::move (key), requestText.trim());

    {
        const juce::ScopedLock sl (plannerLock);
        plannerStatus.busy      = true;
        plannerStatus.message   = "writing...";
        plannerStatus.startedMs = juce::Time::getMillisecondCounter();
    }

    logChange ("asked the planner for   " + requestText.trim());
    plannerJob->startThread();
    stateChanged.sendChangeMessage();
    return true;
}

GhostbandProcessor::PlannerStatus GhostbandProcessor::getPlannerStatus() const
{
    const juce::ScopedLock sl (plannerLock);
    return plannerStatus;
}

void GhostbandProcessor::plannerFinished (const gb::PlannerResult& result, const juce::String&)
{
    juce::String applyError;
    const bool applied = result.ok && applyWrittenSong (result, applyError);

    {
        const juce::ScopedLock sl (plannerLock);
        plannerStatus.busy         = false;
        plannerStatus.anyResult    = true;
        plannerStatus.lastOk       = applied;
        plannerStatus.servedBy     = juce::String (result.servedBy);
        plannerStatus.inputTokens  = result.inputTokens;
        plannerStatus.outputTokens = result.outputTokens;
        plannerStatus.message      = ! result.ok  ? juce::String (result.error)
                                   : ! applied    ? applyError
                                                  : juce::String (result.explanation);
    }

    if (! result.ok)
        logChange ("planner failed   " + juce::String (result.error));

    stateChanged.sendChangeMessage();
}

bool GhostbandProcessor::applyWrittenSong (const gb::PlannerResult& result, juce::String& error)
{
    GB_WORK ("apply written song");

    if (! result.ok)
    {
        error = juce::String (result.error);
        return false;
    }

    rememberForUndo();

    gb::SongPlan current;
    {
        const juce::ScopedLock sl (stateLock);
        current = plan;
        current.complexity = complexity.load();
        current.humanize   = humanize.load();
        current.fills      = fills.load();
        current.intuition  = intuition.load();
        current.seed       = static_cast<unsigned> (std::max (1, seed.load()));
    }

    const gb::SongPlan merged = gb::mergeChart (current, result.plan);

    // Saved as a file first, then loaded through the same path as every other
    // song. The written song is then a song like any other: Reload re-reads it,
    // it can be edited in a text editor, it can be a take - and a chart that
    // cost money to write is never lost to the next roll.
    const juce::String stamp = juce::Time::getCurrentTime().formatted ("%Y-%m-%d %H%M%S");
    const juce::String title = juce::File::createLegalFileName (juce::String (merged.title)).trim();
    const juce::File file = writtenSongsFolder().getChildFile ((title.isEmpty() ? juce::String ("Written")
                                                                                : title)
                                                               + " " + stamp + ".json");

    if (! file.replaceWithText (juce::String (merged.toJson())))
    {
        error = "Could not save the written song to " + file.getFullPathName();
        return false;
    }

    logChange ("song written by the planner   " + juce::String (merged.title)
               + (result.servedBy.empty() ? juce::String()
                                          : "   (" + juce::String (result.servedBy) + ", "
                                              + writingWithEffort + ", "
                                              + juce::String (result.inputTokens) + " in / "
                                              + juce::String (result.outputTokens) + " out)"));

    loadPlan (file);
    return true;
}

void GhostbandProcessor::loadPlan (const juce::File& file)
{
    GB_WORK ("load plan");
    logChange ("song loaded   " + file.getFileNameWithoutExtension());
    gb::SongPlan loaded;
    std::string error;

    if (! gb::SongPlan::load (file.getFullPathName().toStdString(), loaded, error))
    {
        const juce::ScopedLock sl (stateLock);
        status.ok = false;
        status.message = juce::String (error);
        stateChanged.sendChangeMessage();
        return;
    }

    // The song under the playhead is about to be replaced. Whatever the old one
    // was holding has to be released by the audio thread, and the new one
    // starts at its own beginning rather than wherever the last one had got to.
    flushPending.store (true);
    rewindPending.store (true);

    // Read the song's own complaints before adopting it. Cheap - it walks the
    // sections once - and it is the only thing that can tell somebody their
    // chord was a typo rather than their instrument being misconfigured.
    juce::StringArray warnings;
    for (const std::string& w : loaded.faults())
        warnings.add (juce::String (w));

    {
        const juce::ScopedLock sl (stateLock);
        plan     = loaded;
        planFile = file;

        // Adopt the plan's dials so the UI reflects the file that was just
        // loaded rather than whatever the sliders happened to be showing.
        complexity.store (plan.complexity);
        humanize.store   (plan.humanize);
        fills.store      (plan.fills);
        intuition.store  (plan.intuition);
        seed.store       (static_cast<int> (plan.seed));

        juce::String profileError;
        resolveProfiles (profileError);
        status.message = profileError;
        status.planWarnings = warnings;
    }

    // A freshly loaded song has no unsaved edits, whatever the last one had.
    // The flag was only ever cleared by SAVING, so an edit made before loading
    // another song left the new one permanently marked as edited - which was
    // invisible while nothing read the flag, and would have been the first
    // thing anybody noticed now that something does.
    planDirty = false;

    // Worth a line each in the change log as well as on screen - "why did the
    // chorus go silent" is a question asked days later, and the answer should
    // not depend on having had the window open at the time.
    for (const juce::String& w : warnings)
        logChange ("song warning   " + w);

    regenerate();
}

//==============================================================================
// Calibration

void GhostbandProcessor::enterCalibration()
{
    std::vector<CalibrationStep> steps;

    {
        const juce::ScopedLock sl (stateLock);

        // Drums first: seventeen voices is the biggest and most error-prone map,
        // and the one the headless probe could not read.
        for (int v = 0; v < static_cast<int> (gb::DrumVoice::Count); ++v)
        {
            const gb::DrumVoice voice = static_cast<gb::DrumVoice> (v);
            const int note = kit.noteFor (voice);
            if (note < 0) continue;

            CalibrationStep s;
            s.label   = juce::String (gb::drumVoiceName (voice)).replace ("_", " ");
            s.hint    = "should sound like a " + s.label;
            s.note    = note;
            s.channel = kit.channel;
            s.isDrum  = true;
            steps.push_back (s);
        }

        // Then the bass, whose lowest playable note decides how heavy a drop
        // tuning actually sounds.
        {
            CalibrationStep s;
            s.label   = "bass lowest note";
            s.hint    = "the lowest note the bass can play in " + juce::String (plan.bassTuning);
            s.note    = bassProfile.lowestNoteFor (plan.bassTuning);
            s.channel = bassProfile.channel;
            s.isDrum  = false;
            steps.push_back (s);

            CalibrationStep oct;
            oct.label   = "bass octave up";
            oct.hint    = "an octave above the lowest note";
            oct.note    = juce::jmin (127, s.note + 12);
            oct.channel = bassProfile.channel;
            oct.isDrum  = false;
            steps.push_back (oct);

            // The top of the bass, which nothing could reach until now.
            // BassProfile has carried a highest_note since it was written and
            // calibration never offered it, so the number has never been
            // checked against a real instrument by anyone.
            CalibrationStep hi;
            hi.label   = "bass highest note";
            hi.hint    = "the highest note the bass can play";
            hi.note    = bassProfile.highestNote;
            hi.channel = bassProfile.channel;
            hi.isDrum  = false;
            steps.push_back (hi);
        }

        // Guitar and piano. A phrase instrument gets its phrase keys, since a
        // wrong one triggers the wrong riff; a note-driven one gets the top and
        // bottom of the range it will be voiced into.
        auto addPhraseSteps = [&steps] (const gb::PhraseProfile& p, const juce::String& what,
                                        bool present)
        {
            if (! present) return;

            if (p.isPhraseDriven())
            {
                for (const auto& key : p.allPhraseKeys())
                {
                    CalibrationStep s;
                    s.label   = what + " phrase: " + juce::String (gb::phraseFeelName (key.first));
                    s.hint    = "should start a " + juce::String (gb::phraseFeelName (key.first))
                              + " " + what + " part";
                    s.note    = key.second;
                    s.channel = p.channel;
                    s.isDrum  = false;
                    steps.push_back (s);
                }
            }

            // A STROKE instrument (Power Riffer, Guitar Strum) has no chord
            // range to walk - its keys fret and pick. It offers each stroke key
            // instead: Play it (with no chord held, the open strings sound) and
            // nudge it until it does what its name says.
            if (p.strokeMode)
            {
                const struct { const char* name; int note; const char* hint; } strokes[] = {
                    { "down",      p.strokeDown,    "a downstroke" },
                    { "up",        p.strokeUp,      "an upstroke" },
                    { "palm mute", p.strokePalm,    "a palm-muted stroke" },
                    { "down hit",  p.strokeHitDown, "a dead, muted hit" },
                    { "up hit",    p.strokeHitUp,   "a dead, muted hit, upward" },
                    { "stop",      p.strokeStop,    "silence: it stops whatever rings" } };
                for (const auto& k : strokes)
                {
                    if (k.note < 0) continue;
                    CalibrationStep s;
                    s.label   = what + " stroke: " + k.name;
                    s.hint    = juce::String ("should play ") + k.hint;
                    s.note    = k.note;
                    s.channel = p.channel;
                    s.isDrum  = false;
                    steps.push_back (s);
                }
                return;
            }

            CalibrationStep lo;
            lo.label   = what + " lowest chord note";
            lo.hint    = "the bottom of the range " + what + " chords are voiced into";
            lo.note    = p.chordLowest;
            lo.channel = p.channel;
            lo.isDrum  = false;
            steps.push_back (lo);

            CalibrationStep hi;
            hi.label   = what + " highest chord note";
            hi.hint    = "the top of that range";
            hi.note    = p.chordHighest;
            hi.channel = p.channel;
            hi.isDrum  = false;
            steps.push_back (hi);

        };

        addPhraseSteps (guitarProfile, "guitar", haveGuitar);

        // The second guitar, which was simply missing from this list.
        //
        // Calibrate is how a profile stops being a guess, and Shreddage's is
        // the profile that most needs it: its range is written down as
        // "reasoned rather than measured - walk the Calibrate screen to confirm
        // it", and the screen did not offer it. The one instrument whose file
        // asks to be calibrated was the one instrument that could not be.
        addPhraseSteps (guitar2Profile, "guitar 2", haveGuitar2);

        addPhraseSteps (pianoProfile,  "piano",  havePiano);
    }

    {
        const juce::ScopedLock sl (stateLock);
        calibrationSteps = std::move (steps);
        calibrationEdited = false;
    }

    calibrating.store (true);
    stateChanged.sendChangeMessage();
}

void GhostbandProcessor::exitCalibration()
{
    calibrating.store (false);
    stateChanged.sendChangeMessage();
}

int GhostbandProcessor::getCalibrationStepCount() const
{
    const juce::ScopedLock sl (stateLock);
    return static_cast<int> (calibrationSteps.size());
}

GhostbandProcessor::CalibrationStep GhostbandProcessor::getCalibrationStep (int index) const
{
    const juce::ScopedLock sl (stateLock);
    if (index < 0 || index >= static_cast<int> (calibrationSteps.size()))
        return {};
    return calibrationSteps[static_cast<size_t> (index)];
}

void GhostbandProcessor::applyChannels()
{
    {
        const juce::ScopedLock sl (stateLock);

        // Setting a slot's channel sets the channel of the INSTRUMENT in that
        // slot, and remembers it against that instrument. Putting Shreddage in
        // the guitar slot and moving that slot to 11 should not mean IRON 2 is
        // on 11 the next time a song uses it there.
        const auto assign = [this] (int wanted, const std::string& instrument,
                                    const std::string& id, int& target)
        {
            target = juce::jlimit (1, 16, wanted);

            const std::string key = instrumentKeyFor (instrument, id);
            if (! key.empty())
                learnedChannels[key] = target;
        };

        assign (channelDrums.load(),   kit.instrument,            kit.id,            kit.channel);
        assign (channelBass.load(),    bassProfile.instrument,    bassProfile.id,    bassProfile.channel);
        if (haveGuitar)  assign (channelGuitar.load(),  guitarProfile.instrument,  guitarProfile.id,  guitarProfile.channel);
        if (haveGuitar2) assign (channelGuitar2.load(), guitar2Profile.instrument, guitar2Profile.id, guitar2Profile.channel);
        if (havePiano)   assign (channelPiano.load(),   pianoProfile.instrument,   pianoProfile.id,   pianoProfile.channel);

        saveLearnedControls();
    }
    regenerate();
    sendLevels();
}

void GhostbandProcessor::testPart (int part)
{
    // Deliberately unmistakable: a drum pattern, a walking bass figure, and a
    // held chord for the pitched parts. If you hear nothing, that part's MIDI is
    // not arriving.
    struct Figure { int channel; std::vector<int> notes; bool chord; };

    Figure f;
    {
        const juce::ScopedLock sl (stateLock);

        // A pitched part is tested inside the range its own profile says the
        // instrument sounds in, never at fixed notes.
        //
        // The guitar was hard-coded to 52, 55, 59 - every one of which is in
        // IRON 2's silent keyswitch zone, which is why Test sent visible MIDI
        // and made no sound whatsoever. A guessed range is exactly what the
        // profiles exist to replace.
        const auto chordIn = [] (const gb::PhraseProfile& prof)
        {
            const int lo   = juce::jlimit (0, 120, prof.chordLowest);
            const int span = juce::jmax (7, prof.chordHighest - lo);
            const int root = lo + juce::jmin (2, span / 8);

            return std::vector<int> { root,
                                      juce::jmin (127, root + 4),
                                      juce::jmin (127, root + 7) };
        };

        switch (part)
        {
            case 1:
            {
                // Walks up from the lowest note the profile claims, through an
                // octave above it. If only the higher notes sound, the claimed
                // bottom of the range is wrong - which is a thing worth being
                // able to hear rather than having to guess at.
                const int lo = juce::jlimit (12, 100, bassProfile.lowestNoteFor (plan.bassTuning));
                f = { bassProfile.channel, { lo, lo + 5, lo + 12, lo + 17 }, false };
                break;
            }
            case 2:  f = { guitarProfile.channel,  chordIn (guitarProfile),  true }; break;
            case 4:  f = { guitar2Profile.channel, chordIn (guitar2Profile), true }; break;
            case 3:  f = { pianoProfile.channel,  chordIn (pianoProfile),  true }; break;
            default: f = { kit.channel, { kit.noteFor (gb::DrumVoice::Kick),
                                          kit.noteFor (gb::DrumVoice::HatClosed),
                                          kit.noteFor (gb::DrumVoice::Snare),
                                          kit.noteFor (gb::DrumVoice::HatClosed) }, false };
                     break;
        }

        // A kit that is missing a piece reports -1 for it; dropping those beats
        // is better than firing note -1 at something.
        f.notes.erase (std::remove_if (f.notes.begin(), f.notes.end(),
                                       [] (int n) { return n < 0 || n > 127; }),
                       f.notes.end());
    }

    if (f.notes.empty())
        return;

    {
        static const char* names[] = { "drums", "bass", "guitar", "piano", "guitar 2" };
        juce::String notes;
        for (int n : f.notes)
            notes += (notes.isEmpty() ? "" : " ") + juce::String (n);

        const juce::ScopedLock sl (stateLock);
        lastMidiReport = juce::String ("Test ") + names[juce::jlimit (0, 4, part)]
                       + ": notes " + notes + " on channel " + juce::String (f.channel);
    }

    const double sr = juce::jmax (8000.0, getSampleRate());
    const int step = static_cast<int> (0.32 * sr);
    const int hold = static_cast<int> (0.28 * sr);

    const juce::SpinLock::ScopedLockType lock (auditionLock);

    // Make sure the part is audible before testing it - a level knob left down
    // would look exactly like broken routing.
    pendingAuditions.push_back ({ 0, juce::MidiMessage::controllerEvent (f.channel, 7, 127) });

    if (f.chord)
    {
        for (int n : f.notes)
        {
            pendingAuditions.push_back ({ 0, juce::MidiMessage::noteOn (f.channel, n, (juce::uint8) 100) });
            pendingAuditions.push_back ({ static_cast<int> (1.2 * sr),
                                          juce::MidiMessage::noteOff (f.channel, n) });
        }
    }
    else
    {
        int at = 0;
        for (int n : f.notes)
        {
            pendingAuditions.push_back ({ at, juce::MidiMessage::noteOn (f.channel, n, (juce::uint8) 105) });
            pendingAuditions.push_back ({ at + hold, juce::MidiMessage::noteOff (f.channel, n) });
            at += step;
        }
    }
}

void GhostbandProcessor::teachControl (int part, int cc)
{
    // channelForPart, not a second copy of the same switch. The copy that used
    // to live here had the same hole - no case for the second guitar - so the
    // learn sweep went to the rhythm guitar. Two functions that must agree
    // about which instrument a part speaks to should not be two functions.
    const int channel = channelForPart (part);

    // Claim the wire for the length of the sweep.
    //
    // Change detection above already stops the levels repeating themselves, but
    // an edit that moves a level control's own CC would still legitimately send
    // one - and a MIDI Learn cannot tell a legitimate message from the sweep it
    // is waiting for. It takes the first thing it hears. So for as long as a
    // Teach is in flight, nothing else is allowed to speak.
    // The 64-bit counter, because the 32-bit one wraps every 49.7 days and the
    // arithmetic below it is unsigned: near the wrap, `counter + 2500` lands at
    // a tiny number, the comparison in sendLevels goes false immediately, and
    // the guard that stops the mix knobs talking over a MIDI Learn silently
    // does nothing. Astronomically unlikely and free to remove.
    teachingUntil.store (static_cast<juce::int64> (juce::Time::getMillisecondCounterHiRes()) + 2500);

    const double sr = juce::jmax (8000.0, getSampleRate());

    const juce::SpinLock::ScopedLockType lock (auditionLock);
    // A full sweep down and back up over about a second, so the movement is
    // unmistakable to whatever is listening.
    for (int i = 0; i <= 24; ++i)
    {
        const int value = (i <= 12) ? (i * 127 / 12) : ((24 - i) * 127 / 12);
        pendingAuditions.push_back ({ static_cast<int> (i * 0.04 * sr),
                                      juce::MidiMessage::controllerEvent (channel, cc, value) });
    }
}

// The channel a part speaks on. Duplicated nowhere else, because getting it
// wrong sends a controller message to the wrong instrument.
int GhostbandProcessor::channelForPart (int part) const
{
    const juce::ScopedLock sl (stateLock);
    switch (part)
    {
        case 0:  return kit.channel;
        case 1:  return bassProfile.channel;
        case 3:  return pianoProfile.channel;
        // Four is the second guitar, and it was missing from this switch, so it
        // fell through to the rhythm guitar's channel. Every Teach sweep and
        // every Test aimed at a GTR 2 control therefore went to IRON 2 on
        // channel 2 rather than to Shreddage on 11: the knob you were trying to
        // teach never saw the controller move, and a knob you were not looking
        // at did. That is the whole reason mappings kept landing on the wrong
        // instrument.
        case 4:  return guitar2Profile.channel;
        default: return guitarProfile.channel;
    }
}

void GhostbandProcessor::sendControlNow (int part, int index)
{
    int cc = -1;
    double amount = 0.0;

    {
        const juce::ScopedLock sl (stateLock);
        const auto* prof = controlSetFor (part);
        if (prof == nullptr || index < 0
            || index >= static_cast<int> (prof->all().size()))
            return;

        const auto& def = prof->all()[static_cast<size_t> (index)];
        cc = def.cc;

        // valueAt(0) is the bottom of the declared range, which for a parked
        // control is the value it was parked at.
        amount = def.valueAt (0.0);
    }

    if (cc < 0)
        return;

    const int value   = juce::jlimit (0, 127, juce::roundToInt (amount * 127.0));

    // Resolved before the audition lock is taken: channelForPart wants the
    // state lock, and taking the two in this order here and the other order
    // anywhere else is how a deadlock gets built.
    const int channel = channelForPart (part);

    const juce::SpinLock::ScopedLockType lock (auditionLock);
    pendingAuditions.push_back ({ 0, juce::MidiMessage::controllerEvent (channel, cc, value) });
}

void GhostbandProcessor::walkControl (int part, int index)
{
    int cc = -1, positions = 0;

    {
        const juce::ScopedLock sl (stateLock);
        const auto* prof = controlSetFor (part);
        if (prof == nullptr || index < 0
            || index >= static_cast<int> (prof->all().size()))
            return;

        const auto& def = prof->all()[static_cast<size_t> (index)];
        cc        = def.cc;
        positions = def.isSelect() ? def.positions : 0;
    }

    if (cc < 0 || positions < 2)
        return;

    const double sr      = juce::jmax (8000.0, getSampleRate());
    const int    channel = channelForPart (part);

    // Half a second on each, which is slow enough to read a name off a plugin's
    // display and still finishes a thirty-way list in fifteen seconds.
    const juce::SpinLock::ScopedLockType lock (auditionLock);
    for (int p = 0; p < positions; ++p)
    {
        const int value = juce::jlimit (0, 127,
                              juce::roundToInt (p * 127.0 / (positions - 1)));
        pendingAuditions.push_back ({ static_cast<int> (p * 0.5 * sr),
                                      juce::MidiMessage::controllerEvent (channel, cc, value) });
    }
}

//==============================================================================
// Taught control mappings, kept per instrument.
//
// One file, outside the project, shared by every song and every gig. A mapping
// says which of an instrument's knobs sits on which CC, which is a fact about
// the plugin in the rack rather than about the profile file naming it - and
// seven files describe one SSD5.

static juce::File& learnedControlsOverride()
{
    static juce::File f;
    return f;
}

void GhostbandProcessor::setLearnedControlsFileForTesting (const juce::File& f)
{
    learnedControlsOverride() = f;
}

//==============================================================================
static juce::File& changeLogOverride()
{
    static juce::File f;
    return f;
}

void GhostbandProcessor::setChangeLogFileForTesting (const juce::File& f)
{
    changeLogOverride() = f;
}

juce::File GhostbandProcessor::changeLogFile()
{
    if (changeLogOverride() != juce::File())
        return changeLogOverride();

    return juce::File::getSpecialLocation (juce::File::userApplicationDataDirectory)
               .getChildFile ("Ghostband")
               .getChildFile ("changes.log");
}

void GhostbandProcessor::logChange (const juce::String& what) const
{
    if (changeLogQuiet.load() || what.isEmpty())
        return;

    const juce::File f = changeLogFile();

    // Rolled rather than left to grow without limit. One previous file is kept:
    // a log that eats a gigabyte is a bug, and a log that silently discards the
    // week you actually needed is worse, so the cut is generous and the old
    // half survives.
    if (f.getSize() > 2 * 1024 * 1024)
    {
        const juce::File old = f.getSiblingFile (f.getFileName() + ".1");
        old.deleteFile();
        f.moveFileTo (old);
    }

    f.getParentDirectory().createDirectory();
    f.appendText (juce::Time::getCurrentTime().formatted ("%Y-%m-%d %H:%M:%S  ")
                  + what + "\n");
}

void GhostbandProcessor::logChange (const juce::String& what, const juce::String& from,
                                    const juce::String& to) const
{
    // Nothing actually moved. Worth checking here rather than at forty call
    // sites, and it is what lets the editor poll a snapshot without having to
    // work out for itself whether each field is news.
    if (from == to)
        return;

    logChange (what + "   " + from + " -> " + to);
}

// Beside the takes and the learned controls, because a report nobody can find
// is a report nobody sends.
static juce::File& stallLogOverride()
{
    static juce::File f;
    return f;
}

void GhostbandProcessor::setStallLogFileForTesting (const juce::File& f)
{
    stallLogOverride() = f;
}

juce::File GhostbandProcessor::stallLogFile()
{
    if (stallLogOverride() != juce::File())
        return stallLogOverride();

    return juce::File::getSpecialLocation (juce::File::userApplicationDataDirectory)
               .getChildFile ("Ghostband")
               .getChildFile ("stalls.log");
}

juce::File GhostbandProcessor::learnedControlsFile()
{
    if (learnedControlsOverride() != juce::File())
        return learnedControlsOverride();

    return juce::File::getSpecialLocation (juce::File::userApplicationDataDirectory)
               .getChildFile ("Ghostband")
               .getChildFile ("learned-controls.json");
}

std::string GhostbandProcessor::instrumentKeyFor (const std::string& instrument,
                                                 const std::string& id)
{
    return instrument.empty() ? id : instrument;
}

// Reads the store from disk into the two maps given (cleared first).
static void readLearnedFile (const juce::File& f,
                             std::map<std::string, gb::ControlSet>& controlsOut,
                             std::map<std::string, int>& channelsOut)
{
    controlsOut.clear();
    channelsOut.clear();

    if (! f.existsAsFile())
        return;

    juce::var parsed = juce::JSON::parse (f.loadFileAsString());
    auto* obj = parsed.getDynamicObject();
    if (obj == nullptr)
        return;

    const auto readControls = [&controlsOut] (const juce::DynamicObject& from)
    {
        for (const auto& entry : from.getProperties())
        {
            gb::ControlSet set;
            if (gb::parseControlsJson (entry.value.toString().toStdString(), set))
                controlsOut[entry.name.toString().toStdString()] = set;
        }
    };

    // The first version of this file was a flat map of instrument to controls.
    // Read it either way rather than throwing away what somebody has taught.
    if (obj->hasProperty ("controls") || obj->hasProperty ("channels"))
    {
        if (auto* c = obj->getProperty ("controls").getDynamicObject())
            readControls (*c);

        if (auto* ch = obj->getProperty ("channels").getDynamicObject())
            for (const auto& entry : ch->getProperties())
                channelsOut[entry.name.toString().toStdString()]
                    = juce::jlimit (1, 16, static_cast<int> (entry.value));
    }
    else
    {
        readControls (*obj);
    }
}

void GhostbandProcessor::loadLearnedControls()
{
    readLearnedFile (learnedControlsFile(), learnedControls, learnedChannels);

    learnedControlsSynced.clear();
    for (const auto& entry : learnedControls)
        learnedControlsSynced[entry.first] = entry.second.toJson();
    learnedChannelsSynced = learnedChannels;
}

void GhostbandProcessor::saveLearnedControls() const
{
    GB_WORK ("save mappings");
    const juce::File f = learnedControlsFile();
    f.getParentDirectory().createDirectory();

    // MERGE, never overwrite (audit B-11, 2026-11-28). Each Ghostband reads this
    // file once, when it is created, and two in one rackspace is normal - so the
    // old save, which wrote this instance's whole copy, erased whatever the other
    // taught in the meantime. Now: read what is on disk NOW, lay over it only the
    // entries this instance has changed since it last synced, write that, and
    // take the result back as this instance's own view.
    {
        std::map<std::string, gb::ControlSet> onDisk;
        std::map<std::string, int> channelsOnDisk;
        readLearnedFile (f, onDisk, channelsOnDisk);

        for (const auto& entry : learnedControls)
        {
            const std::string now = entry.second.toJson();
            const auto was = learnedControlsSynced.find (entry.first);
            if (was == learnedControlsSynced.end() || was->second != now)
                onDisk[entry.first] = entry.second;      // this instance changed it
        }
        for (const auto& entry : learnedChannels)
        {
            const auto was = learnedChannelsSynced.find (entry.first);
            if (was == learnedChannelsSynced.end() || was->second != entry.second)
                channelsOnDisk[entry.first] = entry.second;
        }

        learnedControls = onDisk;
        learnedChannels = channelsOnDisk;
        learnedControlsSynced.clear();
        for (const auto& entry : learnedControls)
            learnedControlsSynced[entry.first] = entry.second.toJson();
        learnedChannelsSynced = learnedChannels;
    }

    auto* controls = new juce::DynamicObject();
    for (const auto& entry : learnedControls)
        controls->setProperty (juce::Identifier (juce::String (entry.first)),
                               juce::String (entry.second.toJson()));

    auto* channels = new juce::DynamicObject();
    for (const auto& entry : learnedChannels)
        channels->setProperty (juce::Identifier (juce::String (entry.first)), entry.second);

    auto* obj = new juce::DynamicObject();
    obj->setProperty ("controls", juce::var (controls));
    obj->setProperty ("channels", juce::var (channels));

    juce::var wrapper (obj);
    f.replaceWithText (juce::JSON::toString (wrapper, false));
}

//==============================================================================
// The take library.
//
// Same storage shape as the taught controls above - a JSON file beside them in
// %APPDATA%/Ghostband - and read from disk on every call rather than cached.
// Two Ghostbands in one rackspace is normal, and a cached list would mean each
// held a private copy and the last one to save silently erased the other's.

static juce::File& takesOverride()
{
    static juce::File f;
    return f;
}

void GhostbandProcessor::setTakesFileForTesting (const juce::File& f)
{
    takesOverride() = f;
}

juce::File GhostbandProcessor::takesFile()
{
    if (takesOverride() != juce::File())
        return takesOverride();

    return juce::File::getSpecialLocation (juce::File::userApplicationDataDirectory)
               .getChildFile ("Ghostband")
               .getChildFile ("takes.json");
}

std::vector<GhostbandProcessor::Take> GhostbandProcessor::readTakes() const
{
    std::vector<Take> out;

    const juce::File f = takesFile();
    if (! f.existsAsFile())
        return out;

    const juce::var parsed = juce::JSON::parse (f.loadFileAsString());
    const juce::Array<juce::var>* list = parsed.getArray();
    if (list == nullptr)
        return out;

    // A missing property reads back as a void var, which converts to zero. Read
    // through a default instead: a take written by an older build that had no
    // fills dial should recall at the dial's own default, not at silence.
    const auto number = [] (const juce::DynamicObject& o, const char* key, double fallback)
    {
        const juce::var v = o.getProperty (juce::Identifier (key));
        return v.isVoid() ? fallback : static_cast<double> (v);
    };

    for (const juce::var& v : *list)
    {
        auto* o = v.getDynamicObject();
        if (o == nullptr) continue;

        Take t;
        t.name     = o->getProperty ("name").toString();
        t.songName = o->getProperty ("song").toString();
        t.planPath = o->getProperty ("plan_path").toString();
        t.planJson = o->getProperty ("plan").toString();
        t.savedAt  = o->getProperty ("saved").toString();

        t.seed       = static_cast<int> (number (*o, "seed", 1.0));
        t.complexity = juce::jlimit (0.0, 1.0, number (*o, "complexity", 0.5));
        t.humanize   = juce::jlimit (0.0, 1.0, number (*o, "humanize",   0.5));
        t.fills      = juce::jlimit (0.0, 1.0, number (*o, "fills",      0.62));
    t.intuition  = juce::jlimit (0.0, 1.0, number (*o, "intuition",  0.5));
        for (int i = 0; i < 5; ++i)
            t.busy[i] = juce::jlimit (-1.0, 1.0, number (*o, ("busy" + std::to_string (i)).c_str(), 0.0));
        t.shred      = juce::jlimit (-1.0, 1.0, number (*o, "shred", 0.0));
        t.climb      = juce::jlimit (-1.0, 1.0, number (*o, "climb", 0.0));
        t.theme      = juce::jlimit (-1.0, 1.0, number (*o, "theme", 0.0));
        t.tricks     = juce::jlimit (-1.0, 1.0, number (*o, "tricks", 0.0));

        // A take with no name cannot be picked out of a list, and one with no
        // song cannot be played. Neither is worth carrying forward.
        if (t.name.isNotEmpty() && t.planJson.isNotEmpty())
            out.push_back (t);
    }

    return out;
}

bool GhostbandProcessor::writeTakes (const std::vector<Take>& takes) const
{
    const juce::File f = takesFile();
    f.getParentDirectory().createDirectory();

    juce::Array<juce::var> list;
    for (const Take& t : takes)
    {
        auto* o = new juce::DynamicObject();
        o->setProperty ("name",       t.name);
        o->setProperty ("song",       t.songName);
        o->setProperty ("plan_path",  t.planPath);
        o->setProperty ("saved",      t.savedAt);
        o->setProperty ("seed",       t.seed);
        o->setProperty ("complexity", t.complexity);
        o->setProperty ("humanize",   t.humanize);
        o->setProperty ("fills",      t.fills);
        o->setProperty ("intuition",  t.intuition);
        for (int i = 0; i < 5; ++i)
            o->setProperty (juce::Identifier ("busy" + juce::String (i)), t.busy[i]);
        o->setProperty ("shred",      t.shred);
        o->setProperty ("climb",      t.climb);
        o->setProperty ("theme",      t.theme);
        o->setProperty ("tricks",     t.tricks);

        // Last, and last for a reason: it is by far the longest value, and a
        // file anyone might open by hand reads better with the short fields at
        // the top of each entry. JSON::toString does the escaping, which is the
        // whole reason the plan is stored as a string rather than spliced in.
        o->setProperty ("plan", t.planJson);

        list.add (juce::var (o));
    }

    return f.replaceWithText (juce::JSON::toString (juce::var (list), true));
}

std::vector<GhostbandProcessor::Take> GhostbandProcessor::getTakes() const
{
    return readTakes();
}

bool GhostbandProcessor::saveTake (const juce::String& name, juce::String& error)
{
    GB_WORK ("save take");
    const juce::String trimmed = name.trim();
    if (trimmed.isEmpty())
    {
        error = "Name the take first.";
        return false;
    }

    Take t;
    t.name    = trimmed;
    t.savedAt = juce::Time::getCurrentTime().formatted ("%Y-%m-%d");

    t.seed       = seed.load();
    t.complexity = complexity.load();
    t.humanize   = humanize.load();
    t.fills      = fills.load();
    t.intuition  = intuition.load();
    for (int i = 0; i < 5; ++i)
        t.busy[i] = busyTrim[i].load();
    t.shred      = shredTrim.load();
    t.climb      = soloClimb.load();
    t.theme      = soloTheme.load();
    t.tricks     = soloTricks.load();

    {
        const juce::ScopedLock sl (stateLock);

        // The dials are written into the stored song as well as beside it. They
        // are read back from the fields beside it, so this changes nothing on
        // recall - but it means the stored text is the song AS PLAYED, and a
        // take lifted out of this file by hand is a working plan rather than
        // one carrying the dial positions of whatever it was saved from.
        gb::SongPlan asPlayed = plan;
        asPlayed.complexity = t.complexity;
        asPlayed.humanize   = t.humanize;
        asPlayed.fills      = t.fills;
        asPlayed.intuition  = t.intuition;
        asPlayed.seed       = static_cast<unsigned> (t.seed);

        t.songName = juce::String (asPlayed.title);
        t.planJson = juce::String (asPlayed.toJson());
        t.planPath = planFile.existsAsFile() ? planFile.getFullPathName() : juce::String();
    }

    std::vector<Take> takes = readTakes();

    // Saving over a name already in the list replaces it. Pressing Save twice
    // with one name means one take everywhere else, and a library that answers
    // it with two rows called the same thing is a library you stop trusting.
    const auto same = std::find_if (takes.begin(), takes.end(),
                                    [&trimmed] (const Take& e)
                                    { return e.name.equalsIgnoreCase (trimmed); });

    if (same != takes.end())
        *same = t;
    else
        takes.push_back (t);

    if (! writeTakes (takes))
    {
        error = "Could not write " + takesFile().getFullPathName();
        return false;
    }

    return true;
}

void GhostbandProcessor::recallTake (int index)
{
    GB_WORK ("recall take");
    {
        const auto t = getTakes();
        if (index >= 0 && index < static_cast<int> (t.size()))
            logChange ("take recalled   " + t[static_cast<size_t> (index)].name);
    }
    const std::vector<Take> takes = readTakes();
    if (index < 0 || index >= static_cast<int> (takes.size()))
        return;

    const Take& t = takes[static_cast<size_t> (index)];

    gb::SongPlan loaded;
    std::string error;

    if (! gb::SongPlan::parse (t.planJson.toStdString(),
                               ("take \"" + t.name + "\"").toStdString(),
                               loaded, error))
    {
        const juce::ScopedLock sl (stateLock);
        status.ok      = false;
        status.message = juce::String (error);
        stateChanged.sendChangeMessage();
        return;
    }

    // Same handover as loadPlan: the audio thread has to let go of the song
    // under the playhead, and the new one starts at its own beginning.
    flushPending.store (true);
    rewindPending.store (true);

    {
        const juce::ScopedLock sl (stateLock);
        plan = loaded;

        // The song still came from a file, and saying so is what keeps Reload
        // meaning "back to what is on disk" and keeps the host session able to
        // find the song again. If that file has since moved, the plan is still
        // whole - it is stored in the take - and the label falls back to the
        // song's own title, which is true rather than merely tidy.
        const juce::File source (t.planPath);
        planFile = source.existsAsFile() ? source : juce::File();

        complexity.store (t.complexity);
        humanize.store   (t.humanize);
        fills.store      (t.fills);
        intuition.store  (t.intuition);
        seed.store       (t.seed);
        for (int i = 0; i < 5; ++i)
            busyTrim[i].store (static_cast<float> (t.busy[i]));
        shredTrim.store  (static_cast<float> (t.shred));
        soloClimb.store  (static_cast<float> (t.climb));
        soloTheme.store  (static_cast<float> (t.theme));
        soloTricks.store (static_cast<float> (t.tricks));

        juce::String profileError;
        resolveProfiles (profileError);
        status.message = profileError;
    }

    regenerate();
}

void GhostbandProcessor::deleteTake (int index)
{
    GB_WORK ("delete take");
    {
        const auto t = getTakes();
        if (index >= 0 && index < static_cast<int> (t.size()))
            logChange ("take deleted   " + t[static_cast<size_t> (index)].name);
    }
    std::vector<Take> takes = readTakes();
    if (index < 0 || index >= static_cast<int> (takes.size()))
        return;

    takes.erase (takes.begin() + index);
    writeTakes (takes);
}

// A part has one mix knob, so it reaches one control.
//
// "level" is the only follow that is answered by a fader rather than by the
// arrangement, and the fader is single. When several controls claimed it the
// knob wrote to all of them at once - on Shreddage that was volume, bite and
// the pickup selector moving together, which reads as the plugin being broken
// rather than as a mapping being wrong.
//
// The FIRST one wins and the rest are released to "none", which is the honest
// outcome: they were not being followed by anything, they were being dragged
// along. Kept as a free function so the two places that can create the state -
// loading from the store, and editing in Settings - cannot disagree about it.
static void enforceSingleLevelControl (gb::ControlSet& controls)
{
    bool seen = false;
    for (gb::ControlDef& c : controls.editable())
    {
        if (c.follows != "level")
            continue;

        if (seen) c.follows = "none";
        else      seen = true;
    }
}

void GhostbandProcessor::mergeLearnedControls (gb::ControlSet& controls,
                                               const std::string& instrument,
                                               const std::string& id)
{
    // A profile that does not name its instrument is its own instrument, which
    // is how every profile written before this behaves unchanged.
    const std::string key = instrument.empty() ? id : instrument;
    if (key.empty())
        return;

    // What the FILE said, before anything is merged over it. Captured here
    // because this is the one place that has both the key and the untouched
    // set, and because a reset needs something to reset to.
    profileControls[key] = controls;

    const auto found = learnedControls.find (key);
    if (found != learnedControls.end())
    {
        // The store carries CC NUMBERS, and nothing else.
        //
        // It used to replace the whole control set - "what was taught wins over
        // what shipped" - which sounds right and is not. MIDI Learn teaches one
        // thing: which of the plugin's knobs sits on which controller. That is a
        // fact about the rack, and it is the reason this store exists at all,
        // because seven profile files describe one SSD5 and teaching it once
        // should be enough.
        //
        // "follows", "type", "positions", "low" and "high" are not taught by
        // anything. They are declared in the profile, next to the comment saying
        // why, under version control. Letting a cached copy of them win meant an
        // edit to a profile was silently reverted on load and then written back
        // over the file on the next save - which is exactly what happened to
        // Shreddage: the file said the tone knobs follow "lead", the store said
        // all three follow "level", the store won, and one mix knob moved three
        // knobs at once.
        //
        // So: the profile keeps its own intent, the store supplies the CC, and a
        // control only the store knows about comes across whole - there is no
        // profile opinion to prefer in that case, and that is what carries a
        // mapping taught against one SSD5 file to the other six.
        auto& mine = controls.editable();

        for (gb::ControlDef& c : mine)
        {
            const int taught = found->second.ccFor (c.name);
            if (taught >= 0)
                c.cc = taught;
        }

        for (const gb::ControlDef& stored : found->second.all())
        {
            const bool known = std::any_of (mine.begin(), mine.end(),
                                            [&stored] (const gb::ControlDef& c)
                                            { return c.name == stored.name; });
            if (! known)
                mine.push_back (stored);
        }

        enforceSingleLevelControl (controls);
        return;
    }

    // Nothing taught for this instrument yet, so the profile's own block seeds
    // the store. This is what carries mappings taught before the store existed
    // across without anyone redoing them.
    if (controls.any())
    {
        learnedControls[key] = controls;
        saveLearnedControls();
    }
}


//==============================================================================
// The instrument key for a part, or empty when the part is not in the song.
static std::string keyForSet (const std::string& instrument, const std::string& id)
{
    return instrument.empty() ? id : instrument;
}

std::string GhostbandProcessor::instrumentKeyForPart (int part) const
{
    switch (part)
    {
        case 0:  return keyForSet (kit.instrument,            kit.id);
        case 1:  return keyForSet (bassProfile.instrument,    bassProfile.id);
        case 2:  return haveGuitar  ? keyForSet (guitarProfile.instrument,  guitarProfile.id)  : std::string();
        case 4:  return haveGuitar2 ? keyForSet (guitar2Profile.instrument, guitar2Profile.id) : std::string();
        case 3:  return havePiano   ? keyForSet (pianoProfile.instrument,   pianoProfile.id)   : std::string();
        default: return {};
    }
}

// Only the CC can differ, and a control can be present on one side and not the
// other. Everything else is taken from the profile every time it loads, so
// comparing it would always report agreement and would be a lie by omission.
juce::String GhostbandProcessor::controlDifferenceSummary (int part) const
{
    const juce::ScopedLock sl (stateLock);

    const gb::ControlSet* now = controlSetFor (part);
    const std::string key = instrumentKeyForPart (part);
    if (now == nullptr || key.empty())
        return {};

    const auto found = profileControls.find (key);
    if (found == profileControls.end())
        return {};

    const gb::ControlSet& file = found->second;
    juce::StringArray out;

    for (const gb::ControlDef& c : now->all())
    {
        const int inFile = file.ccFor (c.name);
        if (inFile < 0)
            out.add (juce::String (c.name) + " is not in the profile at all");
        else if (inFile != c.cc)
            out.add (juce::String (c.name) + " is on CC " + juce::String (c.cc)
                     + ", the profile says " + juce::String (inFile));
    }

    for (const gb::ControlDef& c : file.all())
        if (now->ccFor (c.name) < 0)
            out.add (juce::String (c.name) + " is in the profile and not here");

    return out.joinIntoString ("\n");
}

int GhostbandProcessor::controlsDifferingFromProfile (int part) const
{
    const juce::String s = controlDifferenceSummary (part);
    return s.isEmpty() ? 0 : juce::StringArray::fromLines (s).size();
}

bool GhostbandProcessor::resetControlsToProfile (int part, juce::String& error)
{
    GB_WORK ("reset mappings");

    std::string key;
    {
        const juce::ScopedLock sl (stateLock);

        key = instrumentKeyForPart (part);
        gb::ControlSet* now = controlSetFor (part);

        if (now == nullptr || key.empty())
        {
            error = "That part has no instrument to reset.";
            return false;
        }

        const auto found = profileControls.find (key);
        if (found == profileControls.end())
        {
            error = "Nothing was read from a profile for that instrument.";
            return false;
        }

        *now = found->second;
    }

    // The store is what would put the old numbers straight back on the next
    // load, so dropping the entry is the actual reset - overwriting the merged
    // copy alone would last until the plugin reopened.
    learnedControls.erase (key);
    saveLearnedControls();

    logChange ("mappings reset to profile for " + juce::String (key));

    stateChanged.sendChangeMessage();
    return true;
}

//==============================================================================
int GhostbandProcessor::sectionIndexForBar (int bar) const
{
    const auto secs = getSections();
    for (size_t i = 0; i < secs.size(); ++i)
        if (bar >= secs[i].startBar && bar < secs[i].startBar + secs[i].bars)
            return static_cast<int> (i);

    return -1;
}

// The chords a section is actually playing, one per bar, whether they were
// written down or chosen. A section with no chords in its plan still HAS
// chords - they are in its report - and an interface that showed nothing there
// would be reporting the absence of a setting as the absence of music.
static juce::StringArray chordsForSection (const GhostbandProcessor::SectionEdit& edit,
                                           const gb::SectionReport& report)
{
    juce::StringArray tokens =
        juce::StringArray::fromTokens (edit.chords.isNotEmpty() ? edit.chords
                                                                : juce::String (report.chords),
                                       " ", "");
    tokens.removeEmptyStrings();

    if (tokens.isEmpty())
        return {};

    // A shorter list repeats to fill the bars - that is how the plan format
    // reads them, so expanding has to repeat too or editing bar 5 of a
    // four-chord section would write a chord nobody asked for into bar 1.
    juce::StringArray full;
    for (int b = 0; b < juce::jmax (1, report.bars); ++b)
        full.add (tokens[b % tokens.size()]);

    return full;
}

juce::String GhostbandProcessor::chordAtBar (int bar) const
{
    const int index = sectionIndexForBar (bar);
    if (index < 0)
        return {};

    const auto secs = getSections();
    const auto full = chordsForSection (getSectionEdit (index),
                                        secs[static_cast<size_t> (index)]);

    const int within = bar - secs[static_cast<size_t> (index)].startBar;
    return juce::isPositiveAndBelow (within, full.size()) ? full[within] : juce::String();
}

bool GhostbandProcessor::setChordAtBar (int bar, const juce::String& chord, juce::String& error)
{
    GB_WORK ("edit chord");

    const int index = sectionIndexForBar (bar);
    if (index < 0)
    {
        error = "There is no bar " + juce::String (bar + 1) + " in this song.";
        return false;
    }

    const auto secs = getSections();
    const gb::SectionReport& report = secs[static_cast<size_t> (index)];

    SectionEdit edit = getSectionEdit (index);
    juce::StringArray full = chordsForSection (edit, report);

    const int within = bar - report.startBar;
    if (! juce::isPositiveAndBelow (within, full.size()))
    {
        error = "That bar is not inside its own section, which should be impossible.";
        return false;
    }

    const juce::String wanted = chord.trim();
    if (wanted.isEmpty())
    {
        error = "A bar needs a chord. Type one, or use Edit song to clear the whole section "
                "back to automatic.";
        return false;
    }

    if (full[within] == wanted)
        return true;   // nothing to do, and nothing to log

    const juce::String was = full[within];
    full.set (within, wanted);

    edit.chords = full.joinIntoString (" ");
    applySectionEdit (index, edit);

    logChange ("chord at bar " + juce::String (bar + 1)
                   + " of " + juce::String (report.name),
               was, wanted);
    return true;
}

gb::PhraseProfile* GhostbandProcessor::phraseProfileFor (int part)
{
    // 4 rather than 3, so every part index already saved in a session or used
    // as a key for a control mapping still means what it did.
    if (part == 4) return haveGuitar2 ? &guitar2Profile : nullptr;
    if (part == 3) return havePiano   ? &pianoProfile   : nullptr;
    if (part == 2) return haveGuitar  ? &guitarProfile  : nullptr;
    return nullptr;
}

// Controls belong to every part, not only the two phrase ones. Drums and bass
// have knobs worth reaching and volumes the mix knobs have to find.
// Guitar and piano are optional - a plan that names no profile for them has no
// such instrument, and neither its controls nor its Test button mean anything.
// Saying so is the difference between "this song has no guitar" and what looked
// like every saved mapping being lost.
bool GhostbandProcessor::partIsInSong (int part) const
{
    const juce::ScopedLock sl (stateLock);
    switch (part)
    {
        case 2:  return haveGuitar;
        case 3:  return havePiano;
        case 4:  return haveGuitar2;
        default: return true;      // drums and bass are always present
    }
}

juce::Range<int> GhostbandProcessor::getPlayableRange (int part) const
{
    const juce::ScopedLock sl (stateLock);
    const gb::PhraseProfile* p = nullptr;
    switch (part)
    {
        case 2:  p = &guitarProfile;  break;
        case 3:  p = &pianoProfile;   break;
        case 4:  p = &guitar2Profile; break;
        default: return {};
    }

    // A stroke instrument has no playable range: its keys fret and pick, they
    // are not pitches (Power Riffer, Guitar Strum).
    if (p == nullptr || p->strokeMode || p->chordHighest <= p->chordLowest)
        return {};

    return { p->chordLowest, p->chordHighest };
}

// A phrase instrument performs its own rhythm from the harmony it is handed,
// so there are no hits for a BUSY trim to add or drop. Processor part order.
bool GhostbandProcessor::partIsPhraseDriven (int part) const
{
    const juce::ScopedLock sl (stateLock);
    switch (part)
    {
        case 2:  return haveGuitar  && guitarProfile.isPhraseDriven();
        case 3:  return havePiano   && pianoProfile.isPhraseDriven();
        case 4:  return haveGuitar2 && guitar2Profile.isPhraseDriven();
        default: return false;
    }
}

bool GhostbandProcessor::guitarQuietInSong() const
{
    const juce::ScopedLock sl (stateLock);
    return haveGuitarQuiet;
}

int GhostbandProcessor::guitarQuietChannelForTesting() const
{
    const juce::ScopedLock sl (stateLock);
    return haveGuitarQuiet ? guitarQuietProfile.channel : -1;
}

bool GhostbandProcessor::guitarQuietReachable() const
{
    const juce::ScopedLock sl (stateLock);
    return haveGuitarQuiet && guitarQuietProfile.volumeReachable;
}

bool GhostbandProcessor::guitarQuietTaught() const
{
    const juce::ScopedLock sl (stateLock);
    return haveGuitarQuiet && guitarQuietProfile.controls.hasLevelControl();
}

bool GhostbandProcessor::partVolumeReachable (int part) const
{
    const juce::ScopedLock sl (stateLock);
    switch (part)
    {
        case 0:  return kit.volumeReachable;
        case 1:  return bassProfile.volumeReachable;
        case 2:  return ! haveGuitar  || guitarProfile.volumeReachable;
        case 3:  return ! havePiano   || pianoProfile.volumeReachable;
        case 4:  return ! haveGuitar2 || guitar2Profile.volumeReachable;
        default: return true;
    }
}

gb::ControlSet* GhostbandProcessor::controlSetFor (int part)
{
    switch (part)
    {
        case 0:  return &kit.controls;
        case 1:  return &bassProfile.controls;
        case 2:  return haveGuitar  ? &guitarProfile.controls  : nullptr;
        case 4:  return haveGuitar2 ? &guitar2Profile.controls : nullptr;
        case 3:  return havePiano  ? &pianoProfile.controls  : nullptr;
        default: return nullptr;
    }
}

const gb::ControlSet* GhostbandProcessor::controlSetFor (int part) const
{
    return const_cast<GhostbandProcessor*> (this)->controlSetFor (part);
}

const gb::ControlSet* GhostbandProcessor::controlSetForTesting (int part) const
{
    return controlSetFor (part);
}

// Where a part's mappings are written back to.
std::string GhostbandProcessor::controlSourcePath (int part) const
{
    switch (part)
    {
        case 0:  return kit.sourcePath;
        case 1:  return bassProfile.sourcePath;
        case 2:  return haveGuitar  ? guitarProfile.sourcePath  : std::string();
        case 4:  return haveGuitar2 ? guitar2Profile.sourcePath : std::string();
        case 3:  return havePiano  ? pianoProfile.sourcePath  : std::string();
        default: return {};
    }
}

const gb::PhraseProfile* GhostbandProcessor::phraseProfileFor (int part) const
{
    return const_cast<GhostbandProcessor*> (this)->phraseProfileFor (part);
}

juce::String GhostbandProcessor::controlOwnerName (int part) const
{
    const juce::ScopedLock sl (stateLock);
    const auto* p = phraseProfileFor (part);
    return p != nullptr ? juce::String (p->name) : juce::String ("no instrument");
}

int GhostbandProcessor::getControlCount (int part) const
{
    const juce::ScopedLock sl (stateLock);
    const auto* p = controlSetFor (part);
    return p != nullptr ? static_cast<int> (p->all().size()) : 0;
}

GhostbandProcessor::ControlSlot GhostbandProcessor::getControl (int part, int index) const
{
    const juce::ScopedLock sl (stateLock);
    ControlSlot s;
    const auto* p = controlSetFor (part);
    if (p == nullptr || index < 0 || index >= static_cast<int> (p->all().size()))
        return s;

    const auto& c = p->all()[static_cast<size_t> (index)];
    s.name    = c.name;
    s.cc      = c.cc;
    s.follows = c.follows;
    s.type      = c.type;
    s.positions = c.positions;
    s.low       = c.low;
    s.high      = c.high;
    return s;
}

void GhostbandProcessor::addControl (int part)
{
    {
        const juce::ScopedLock sl (stateLock);
        auto* p = controlSetFor (part);
        if (p == nullptr) return;

        gb::ControlDef c;
        c.name    = "new control";
        c.cc      = p->nextFreeCC();
        c.follows = "intensity";
        if (c.cc < 0) return;   // every controller already spoken for

        p->editable().push_back (c);
    }
    stateChanged.sendChangeMessage();
}

void GhostbandProcessor::removeControl (int part, int index)
{
    {
        const juce::ScopedLock sl (stateLock);
        auto* p = controlSetFor (part);
        if (p == nullptr) return;
        auto& list = p->editable();
        if (index < 0 || index >= static_cast<int> (list.size())) return;
        list.erase (list.begin() + static_cast<std::ptrdiff_t> (index));
    }
    regenerate();
}

void GhostbandProcessor::updateControl (int part, int index, const ControlSlot& slot)
{
    {
        const juce::ScopedLock sl (stateLock);
        auto* p = controlSetFor (part);
        if (p == nullptr) return;
        auto& list = p->editable();
        if (index < 0 || index >= static_cast<int> (list.size())) return;

        auto& c = list[static_cast<size_t> (index)];

        // Naming a control is when Ghostband can help, and the only time it
        // should.
        //
        // Choosing between intensity, lead, level, random, random once, fixed
        // and none asks the owner of a rig to already know how this engine
        // thinks. The first person to map eleven controls got most of them
        // wrong - not carelessly, there was nothing to go on - and one of them,
        // a pitch bend range set to change per song, would have detuned every
        // bend in the solos.
        //
        // So: guess from the name, ONCE, and only while the control still has
        // the default everything. The moment anything has been chosen by hand
        // that choice stands, including through later renames.
        const std::string typed = slot.name.trim().isEmpty()
                                    ? std::string ("control")
                                    : slot.name.trim().toStdString();

        const bool untouched = (c.follows == "intensity" && c.type == "knob"
                                && c.low == 0.0 && c.high == 1.0);
        const bool renamed   = (typed != c.name);

        c.name    = typed;
        c.follows = slot.follows.toStdString();
        c.type      = slot.type.toStdString();
        c.positions = juce::jlimit (0, 128, slot.positions);
        c.low       = juce::jlimit (0.0, 1.0, slot.low);
        c.high      = juce::jlimit (0.0, 1.0, slot.high);

        // A selector with fewer than two positions is not a selector. Rather
        // than silently behaving as a knob, give it a sane default the moment
        // the type is chosen, so the list never shows an impossible mapping.
        if (c.type == "select" && c.positions < 2)
            c.positions = 3;

        // The suggestion, applied after the fields above so it can see whether
        // the edit itself changed anything. An edit that sets follows by hand
        // is not overruled: untouched was measured before the assignment.
        if (renamed && untouched && c.follows == "intensity")
        {
            const gb::ControlSuggestion sug = gb::suggestControl (c.name);
            c.follows   = sug.follows;
            c.type      = sug.type;
            c.low       = sug.low;
            c.high      = sug.high;
            if (sug.positions >= 2) c.positions = sug.positions;

            lastSuggestion = juce::String (c.name) + " follows \"" + sug.follows
                           + "\" - " + sug.because;
        }

        // Choosing "level" here takes it off whatever had it before, because
        // the part has one mix knob and it reaches one control. Done in this
        // direction - the just-edited control wins - since the alternative is
        // the list quietly refusing the choice the owner made a moment ago.
        if (c.follows == "level")
            for (int i = 0; i < static_cast<int> (list.size()); ++i)
                if (i != index && list[static_cast<size_t> (i)].follows == "level")
                    list[static_cast<size_t> (i)].follows = "none";
    }
    regenerate();
}

void GhostbandProcessor::teachControlSlot (int part, int index)
{
    const ControlSlot s = getControl (part, index);
    if (s.cc >= 0)
        teachControl (part, s.cc);
}

bool GhostbandProcessor::saveControls (int part, juce::String& error)
{
    std::string path, e;
    bool ok = false;

    {
        const juce::ScopedLock sl (stateLock);

        path = controlSourcePath (part);
        if (path.empty())
        {
            error = "That part has no instrument profile to save into.";
            return false;
        }

        // Written to the store first, because that is the copy that matters -
        // it is what every song and every other profile for this instrument
        // will read. The profile file is written too, so a profile shared with
        // somebody else still carries a sensible starting point.
        const gb::ControlSet* set  = nullptr;
        const std::string*    inst = nullptr;
        const std::string*    id   = nullptr;

        switch (part)
        {
            case 0:  set = &kit.controls;            inst = &kit.instrument;            id = &kit.id;            break;
            case 1:  set = &bassProfile.controls;    inst = &bassProfile.instrument;    id = &bassProfile.id;    break;
            case 2:  set = &guitarProfile.controls;  inst = &guitarProfile.instrument;  id = &guitarProfile.id;  break;
            case 4:  set = &guitar2Profile.controls; inst = &guitar2Profile.instrument; id = &guitar2Profile.id; break;
            case 3:  set = &pianoProfile.controls;   inst = &pianoProfile.instrument;   id = &pianoProfile.id;   break;
            // Named rather than left to "default", which meant any part index
            // this function did not recognise wrote its mappings into the
            // PIANO. Callers all clamp to 0..4 today, so it never fired - but
            // the last two faults in this file were both a missing case
            // silently resolving to the wrong instrument, and a save is the
            // worst place to find the third.
            default: break;
        }

        if (set != nullptr)
        {
            const std::string key = inst->empty() ? *id : *inst;
            if (! key.empty())
            {
                learnedControls[key] = *set;
                saveLearnedControls();
            }
        }

        switch (part)
        {
            case 0:  ok = kit.save (path, e);            break;
            case 1:  ok = bassProfile.save (path, e);    break;
            case 2:  ok = guitarProfile.save (path, e);  break;
            case 4:  ok = guitar2Profile.save (path, e); break;
            case 3:  ok = pianoProfile.save (path, e);   break;
            default: e = "unknown part"; ok = false;     break;
        }
    }

    if (! ok)
    {
        error = juce::String (e);
        return false;
    }

    error.clear();
    return true;
}

// Called whenever the instruments behind the parts may have changed, so the
// knobs and the plugins agree before a note is played rather than after the
// first knob move.
void GhostbandProcessor::refreshLevels()
{
    sendLevels();
    levelsPending.store (true);
}

void GhostbandProcessor::sendLevels()
{
    // Where each mix knob has to reach.
    //
    // SILENT WHEN NOTHING HAS CHANGED, and that is not an optimisation.
    //
    // regenerate() ends by re-sending the levels, and every edit in the
    // Settings list regenerates. So merely selecting a control fired a
    // controller message at the instrument - and if that instrument had a knob
    // sitting in MIDI Learn, the knob latched onto THAT message instead of the
    // sweep the Teach button was about to send. Shreddage's Pitch Bend Range
    // learned CC 20, which is the second guitar's level, because CC 20 arrived
    // while it was listening.
    //
    // Ghostband was teaching the wrong control to the wrong knob, and doing it
    // while the owner watched and did everything right.
    //
    // This used to send CC 7 - channel volume - and nothing else, on an
    // assumption never tested against a real instrument. Most instrument
    // plugins do not implement CC 7 at all; they expose volume as their own
    // parameter. So the knobs sent a message nobody was listening to and
    // appeared, correctly, to do nothing.
    //
    // Now a part's knob drives whichever of its controls is mapped with
    // follows "level", taught through MIDI Learn like any other.
    //
    // CC 7 is the fallback when a part has no such control, and it was added on
    // the reasoning that it "costs nothing and is right for anything that does
    // respond". That is exactly half true. Kontakt DOES answer CC 7 as
    // instrument volume, so when Shreddage briefly had nothing following
    // "level" the GTR 2 knob became a hidden volume control on it: any position
    // below full turned the guitar down, the host session saved that position,
    // and the solo came back sounding like only the rhythm guitar was playing
    // it. A fallback is not free when it lands on something that listens.
    //
    // So it is now suppressed for a part whose profile says its volume cannot
    // be reached. That flag means "no message controls this", and sending one
    // anyway contradicts the flag - worse, the knob is HIDDEN in that case, so
    // CC 7 kept going out at a level nobody could see or correct. SSD5 sat in
    // exactly that state on channel 10.
    struct Message { int channel, cc, value; const char* part; bool taught; };
    std::vector<Message> out;

    {
        const juce::ScopedLock sl (stateLock);

        struct Part { int channel; float level; const gb::ControlSet* set; bool reachable; };
        const Part parts[7] = {
            { kit.channel,            levelDrums.load(),   &kit.controls,          kit.volumeReachable },
            { bassProfile.channel,    levelBass.load(),    &bassProfile.controls,  bassProfile.volumeReachable },
            { guitarProfile.channel,  levelGuitar.load(),  haveGuitar  ? &guitarProfile.controls  : nullptr, ! haveGuitar  || guitarProfile.volumeReachable },
            { guitar2Profile.channel, levelGuitar2.load(), haveGuitar2 ? &guitar2Profile.controls : nullptr, ! haveGuitar2 || guitar2Profile.volumeReachable },
            { pianoProfile.channel,   levelPiano.load(),   havePiano   ? &pianoProfile.controls   : nullptr, ! havePiano   || pianoProfile.volumeReachable },
            // Guitar 1's quiet instrument follows the GTR knob as well. With no
            // quiet instrument this sends nothing (no controls, unreachable).
            { guitarQuietProfile.channel, levelGuitarQuiet.load(), haveGuitarQuiet ? &guitarQuietProfile.controls : nullptr, haveGuitarQuiet && guitarQuietProfile.volumeReachable },
            { guitarPatternProfile.channel, levelGuitar.load(), haveGuitarPattern ? &guitarPatternProfile.controls : nullptr, haveGuitarPattern && guitarPatternProfile.volumeReachable },
        };

        static const char* partNames[7] = { "drums", "bass", "guitar", "guitar 2", "piano", "guitar (quiet)", "guitar (pattern)" };
        for (size_t pi = 0; pi < 7; ++pi)
        {
            const Part& p = parts[pi];
            const bool isGuitar2 = (pi == 3) && haveGuitar2;
            bool taught = false;

            if (p.set != nullptr)
            {
                for (const auto& def : p.set->all())
                {
                    if (def.follows != "level" || def.cc < 0)
                        continue;

                    // The knob's position runs through the control's own range,
                    // so a level control can be limited or inverted like any
                    // other - some instruments run their gain backwards.
                    const int value = juce::jlimit (0, 127,
                                          juce::roundToInt (def.valueAt (p.level) * 127.0));
                    out.push_back ({ p.channel, def.cc, value, partNames[pi], true });
                    taught = true;

                    if (isGuitar2)
                    {
                        g2LevelChannel.store (p.channel);
                        g2LevelCC.store (def.cc);
                        g2LevelFull.store (value);
                        g2LevelFill.store (juce::jlimit (0, 127, juce::roundToInt (
                                              def.valueAt (p.level * fillsControllerScale (levelGuitar2Fills.load())) * 127.0)));
                    }

                    // One knob, one control. Two places upstream now make a
                    // second "level" impossible to create, but a store written
                    // before them still exists on this machine and on anyone
                    // else's, and a fader that writes to three controllers is
                    // not a fault worth trusting a migration to catch.
                    break;
                }
            }

            if (! taught && p.reachable)
            {
                const int value = juce::jlimit (0, 127, juce::roundToInt (p.level * 127.0f));
                out.push_back ({ p.channel, 7, value, partNames[pi], false });

                if (isGuitar2)
                {
                    g2LevelChannel.store (p.channel);
                    g2LevelCC.store (7);
                    g2LevelFull.store (value);
                    g2LevelFill.store (juce::jlimit (0, 127, juce::roundToInt (p.level * fillsControllerScale (levelGuitar2Fills.load()) * 127.0)));
                }
            }
            else if (! taught && isGuitar2)
            {
                g2LevelCC.store (-1);    // nothing reaches its volume: nothing to lower
            }
        }
    }

    {
        // In the order the parts array above is built, which is NOT the order
        // the part indices run in. This read "piano" against guitar 2's message
        // and "guitar 2" against the piano's, so the one line that reports where
        // a mix knob went was lying about two of the five - and that line is
        // what a mapping problem gets diagnosed from.
        // Each message carries its part's name. Labelling them by position
        // was wrong whenever a part sent nothing: every name after it slid
        // onto the next part's message (2026-10-09: guitar 2's CC 85 read as
        // "guitar").
        juce::String report;
        for (size_t i = 0; i < out.size() && i < 8; ++i)
        {
            const Message& m = out[i];
            report += (report.isEmpty() ? "" : "   ")
                    + juce::String (m.part)
                    + " CC" + juce::String (m.cc)
                    + (m.taught ? "" : "(untaught)")   // CC 7 can be taught too (Kontakt's Output Volume)
                    + " ch" + juce::String (m.channel)
                    + "=" + juce::String (m.value);
        }

        const juce::ScopedLock sl (stateLock);
        lastMidiReport = "Levels sent -  " + report;
    }

    // Not a word while a Teach is in flight. See teachControl.
    if (static_cast<juce::int64> (juce::Time::getMillisecondCounterHiRes()) < teachingUntil.load())
        return;

    // Nothing to say unless something actually moved. A repeat of what the
    // instruments were already told is pure noise on the wire, and noise on
    // the wire is what a MIDI Learn latches onto.
    {
        const juce::ScopedLock sl (stateLock);

        std::vector<int> now;
        now.reserve (out.size() * 3);
        for (const Message& m : out)
        {
            now.push_back (m.channel);
            now.push_back (m.cc);
            now.push_back (m.value);
        }

        if (now == lastLevelsSent)
            return;

        lastLevelsSent = std::move (now);
    }

    const juce::SpinLock::ScopedLockType lock (auditionLock);
    levelMessages.clear();
    for (const Message& m : out)
    {
        const juce::MidiMessage msg = juce::MidiMessage::controllerEvent (m.channel, m.cc,
                                                                         m.value);
        levelMessages.push_back (msg);

        // NOT guitar 2's: the audio thread sends that one, at the level its
        // section wants, only when it changes and never faster than twenty a
        // second. Sending it here as well put two messages on the wire per
        // pixel of a dial drag, most of them repeats - and Kontakt 8 crashed
        // under exactly that burst (owner, 2026-09-27, 13:00).
        // Stopped, there is no audio-thread send, so the dial goes straight out.
        if (m.channel == g2LevelChannel.load() && m.cc == g2LevelCC.load())
            continue;   // its one sender has it (sendGuitar2Level)
        pendingAuditions.push_back ({ 0, msg });
    }
}

// Tells the host the song's tempo (see songTempoParam). Only while Ghostband
// plays the song at the plan's tempo: following the host instead means the
// host's tempo is the one that counts, and setting it would fight the person
// who chose it.
void GhostbandProcessor::publishSongTempo (double bpm)
{
    if (songTempoParam == nullptr || bpm <= 0.0 || ! usePlanTempo.load())
        return;
    const float want = juce::jlimit (kTempoParamLow, kTempoParamHigh, static_cast<float> (bpm));
    if (std::abs (songTempoParam->get() - want) < 0.005f)
        return;
    // A weak reference, not the parameter's raw pointer: if the host drops the
    // plugin before the message loop runs this, the write is skipped instead of
    // landing on freed memory (audit B-18, 2026-11-28).
    juce::WeakReference<GhostbandProcessor> self (this);
    const auto send = [self, want]
    {
        if (self == nullptr || self->songTempoParam == nullptr)
            return;
        auto* param = self->songTempoParam;
        param->beginChangeGesture();
        *param = want;   // notifies the host
        param->endChangeGesture();
    };
    if (juce::MessageManager::getInstanceWithoutCreating() != nullptr
        && ! juce::MessageManager::getInstance()->isThisTheMessageThread())
        juce::MessageManager::callAsync (send);
    else
        send();
}

bool GhostbandProcessor::exportMidi (const juce::File& file, juce::String& error) const
{
    std::shared_ptr<const ExportSnapshot> s;
    {
        const juce::ScopedLock sl (stateLock);
        s = lastExport;
    }
    if (s == nullptr || s->plan.sections.empty())
    {
        error = "Load a song first - there is nothing to export yet.";
        return false;
    }

    if (! file.getParentDirectory().createDirectory())
    {
        error = "Could not create the folder " + file.getParentDirectory().getFullPathName();
        return false;
    }

    std::string e;
    const bool ok = gb::writeMidi (s->plan, s->result.performance, s->kit, s->bass,
                                   file.getFullPathName().toStdString(), e,
                                   s->withGuitar  ? &s->guitar  : nullptr,
                                   s->withPiano   ? &s->piano   : nullptr,
                                   s->withGuitar2 ? &s->guitar2 : nullptr,
                                   s->withGuitarQuiet   ? &s->guitarQuiet   : nullptr,
                                   s->withGuitarPattern ? &s->guitarPattern : nullptr);
    if (! ok)
    {
        error = "Could not export: " + juce::String (e);
        return false;
    }
    logChange ("exported MIDI   " + file.getFileName());
    error.clear();
    return true;
}

juce::File GhostbandProcessor::suggestedExportFile() const
{
    juce::String title;
    {
        const juce::ScopedLock sl (stateLock);
        title = juce::String (plan.title);
    }
    title = juce::File::createLegalFileName (title.trim());
    if (title.isEmpty()) title = "Ghostband song";
    // The folder is made now, before the dialog opens: Windows' save dialog
    // starts somewhere else entirely - the last folder used, Downloads on the
    // owner's machine (2026-10-10) - when the suggested folder does not exist.
    const juce::File folder = juce::File::getSpecialLocation (juce::File::userDocumentsDirectory)
                                  .getChildFile ("Ghostband").getChildFile ("Exports");
    folder.createDirectory();
    return folder.getChildFile (title + ".mid");
}

juce::String GhostbandProcessor::getLastMidiReport() const
{
    const juce::ScopedLock sl (stateLock);
    return lastMidiReport;
}

// True when this part has a control taught to follow its mix knob, so the UI
// can say whether the knob reaches anything real.
bool GhostbandProcessor::levelIsTaught (int part) const
{
    const juce::ScopedLock sl (stateLock);
    const auto* p = controlSetFor (part);
    return p != nullptr && p->hasLevelControl();
}

// Every part's level as the dials have it, queued to go out now. Called with
// auditionLock held. An instrument that finished loading after the last level
// was sent never heard it - Hydra sat at its preset's -9 dB until the GTR 2
// dial was touched - so anything about to make a sound says the levels first.
// Every controller's latest value before `tick`, and each channel's latest
// switch keys (below 30 and from 100 up - keyswitch territory on the phrase
// instruments), sent at `sample`. Audio thread, sequenceLock held. The drum
// channel's notes are drums, not switches, and are left alone.
void GhostbandProcessor::restateBefore (int tick, juce::MidiBuffer& midi, int sample, int numSamples)
{
    // Per call, never static: two Ghostbands in a rackspace run this on two
    // audio threads at once (2026-10-02 audit).
    int lastCC[16][128];
    int lastKey[16][6], lastVel[16][6];   // per channel, per state group: the latest key and ITS velocity
    for (int c = 0; c < 16; ++c)
    {
        for (int n = 0; n < 128; ++n) lastCC[c][n] = -1;
        for (int g = 0; g < 6; ++g) lastKey[c][g] = lastVel[c][g] = -1;
    }

    for (const TimedMessage& t : sequence)
    {
        if (t.tick >= tick) break;
        const juce::MidiMessage& m = t.message;
        const int ch = m.getChannel() - 1;
        if (ch < 0 || ch >= 16) continue;
        if (m.isController())
        {
            const int cc = m.getControllerNumber();
            if (cc != 120 && cc != 123) lastCC[ch][cc] = m.getControllerValue();
        }
        else if (m.isNoteOn())
        {
            const int g = replayGroup[static_cast<size_t> (ch * 128 + m.getNoteNumber())];
            if (g >= 0 && g < 6)
            {
                lastKey[ch][g] = m.getNoteNumber();
                lastVel[ch][g] = m.getVelocity();
            }
        }
    }

    // Inside the block (audit B-10, 2026-11-28): sample + 32 ran past the end of
    // a small block, or of any block a jump landed in the last 32 samples of, and
    // a host that drops events outside the block left a switch key held.
    const int offAt = juce::jmin (sample + 32, juce::jmax (sample, numSamples - 1));
    for (int c = 0; c < 16; ++c)
    {
        for (int n = 0; n < 128; ++n)
            if (lastCC[c][n] >= 0)
                midi.addEvent (juce::MidiMessage::controllerEvent (c + 1, n, lastCC[c][n]), sample);
        for (int g = 0; g < 6; ++g)
            if (lastKey[c][g] >= 0)
            {
                midi.addEvent (juce::MidiMessage::noteOn  (c + 1, lastKey[c][g], (juce::uint8) juce::jlimit (1, 127, lastVel[c][g])), sample);
                midi.addEvent (juce::MidiMessage::noteOff (c + 1, lastKey[c][g]), offAt);
            }
    }
}

void GhostbandProcessor::restateLevelsLocked()
{
    for (const juce::MidiMessage& m : levelMessages)
        if (! isGuitar2Level (m))
            pendingAuditions.push_back ({ 0, m });
    g2LevelDirty.store (true);   // guitar 2's from its one sender
}

bool GhostbandProcessor::sendGuitar2Level (juce::MidiBuffer& midi, int value, int bar, bool fills)
{
    const int cc = g2LevelCC.load();
    if (cc < 0 || value < 0)
        return false;

    const bool mayChange = g2SamplesSinceSend >= static_cast<int> (juce::jmax (8000.0, getSampleRate()) * 0.05);
    if (! mayChange)
        return false;   // too soon; a pending dirty flag waits for the next block

    if (value == g2LevelLastSent && ! g2LevelDirty.exchange (false))
        return false;
    g2LevelDirty.store (false);

    g2SamplesSinceSend = 0;
    midi.addEvent (juce::MidiMessage::controllerEvent (g2LevelChannel.load(), cc, value), 0);
    g2LevelLastSent = value;

    // For the change log (written by the editor's timer - no file work on
    // this thread): what went out, where, and why.
    g2SentValue.store (value);
    g2SentCC.store (cc);
    g2SentBar.store (bar);
    g2SentFills.store (fills);
    g2SentCount.fetch_add (1);
    return true;
}

void GhostbandProcessor::auditionStep (int index)
{
    const CalibrationStep s = getCalibrationStep (index);
    if (s.note < 0) return;

    // A drum is a one-shot, so a short note is plenty. A pitched note needs to
    // ring long enough to judge its pitch.
    const double holdSeconds = s.isDrum ? 0.12 : 0.9;
    const int holdSamples = static_cast<int> (holdSeconds * juce::jmax (8000.0, getSampleRate()));

    const juce::SpinLock::ScopedLockType lock (auditionLock);

    // The dials' levels first - see restateLevelsLocked.
    restateLevelsLocked();
    pendingAuditions.push_back ({ 0, juce::MidiMessage::noteOn (s.channel, s.note, (juce::uint8) 100) });
    pendingAuditions.push_back ({ holdSamples, juce::MidiMessage::noteOff (s.channel, s.note) });
}

void GhostbandProcessor::nudgeCalibrationNote (int index, int delta)
{
    {
        const juce::ScopedLock sl (stateLock);
        if (index < 0 || index >= static_cast<int> (calibrationSteps.size()))
            return;
        auto& s = calibrationSteps[static_cast<size_t> (index)];
        s.note = juce::jlimit (0, 127, s.note + delta);
        calibrationEdited = true;
    }
    auditionStep (index);   // hearing the result immediately is the whole point
    stateChanged.sendChangeMessage();
}

bool GhostbandProcessor::saveCalibration (juce::String& error)
{
    juce::String drumPath;
    std::vector<CalibrationStep> steps;

    {
        const juce::ScopedLock sl (stateLock);
        steps = calibrationSteps;

        // The file the kit was LOADED from, as the bass and the phrase parts already
        // do. Looking the name up again here missed the bundle fallback that loading
        // used, so a song in your own folder, a written one, or the built-in song
        // (all naming "profiles/...") got "No drum profile file to write to" - and
        // the return below threw away the bass, guitar and piano calibration with it
        // (audit B-8, 2026-11-28).
        if (juce::File (juce::String (kit.sourcePath)).existsAsFile())
            drumPath = juce::String (kit.sourcePath);

        const juce::File base = planFile.existsAsFile() ? planFile.getParentDirectory() : juce::File();
        const juce::String rel (plan.drumProfile);
        if (drumPath.isEmpty() && base != juce::File())
        {
            const juce::File a = base.getChildFile (rel);
            const juce::File b = base.getParentDirectory().getChildFile (rel);
            if (a.existsAsFile()) drumPath = a.getFullPathName();
            else if (b.existsAsFile()) drumPath = b.getFullPathName();
        }
        if (drumPath.isEmpty() && juce::File (rel).existsAsFile())
            drumPath = rel;
    }

    if (drumPath.isEmpty())
    {
        error = "No drum profile file to write to. Load a plan that names one.";
        return false;
    }

    // Written as a complete standalone profile rather than patched in place:
    // the file may inherit from a base, and silently rewriting an inherited file
    // would change every other kit that shares it.
    // Only the notes block is replaced. Regenerating the whole file from the
    // struct threw away everything the file said that the struct does not hold:
    // the comments recording what was measured, and the controls block with any
    // mapping saved into it. Calibrating a kit destroyed its knob mappings, and
    // stacked another "_calibrated" onto the id every single time.
    // What actually moved, so a save can never quietly change something nobody
    // meant to touch. Entering calibration selects the first row, so a nudge
    // aimed at a row further down lands on the kick until the row is clicked -
    // which is exactly how a verified kick silently became note 56.
    juce::StringArray changed;

    juce::StringArray entries;
    for (const CalibrationStep& s : steps)
    {
        if (! s.isDrum) continue;

        bool ok = false;
        const gb::DrumVoice v = gb::drumVoiceFromName (s.label.replace (" ", "_").toStdString(), ok);
        if (ok && kit.noteFor (v) != s.note)
            changed.add (s.label + " " + juce::String (kit.noteFor (v))
                         + juce::String (juce::CharPointer_UTF8 ("→")) + juce::String (s.note));

        entries.add ("    \"" + s.label.replace (" ", "_") + "\": " + juce::String (s.note));
    }

    // And what moved in every other part, measured before anything is written.
    // A save with nothing changed used to rewrite every file and say "Saved",
    // which looks exactly like a save that worked (the owner, 2026-10-03,
    // after pressing Save with nothing nudged: "what now?"). Now it says so.
    {
        const juce::ScopedLock sl (stateLock);
        const juce::String arrow (juce::CharPointer_UTF8 ("\xe2\x86\x92"));
        const auto note = [&changed, &arrow] (const CalibrationStep& st, int was)
        {
            if (was >= 0 && was != st.note)
                changed.add (st.label + " " + juce::String (was) + arrow + juce::String (st.note));
        };
        for (const CalibrationStep& st : steps)
        {
            if (st.isDrum) continue;
            if (st.label == "bass lowest note")  note (st, bassProfile.lowestNoteFor (plan.bassTuning));
            if (st.label == "bass highest note") note (st, bassProfile.highestNote);
            const std::pair<juce::String, const gb::PhraseProfile*> parts[] = {
                { "guitar", haveGuitar ? &guitarProfile : nullptr },
                { "guitar 2", haveGuitar2 ? &guitar2Profile : nullptr },
                { "piano", havePiano ? &pianoProfile : nullptr } };
            for (const auto& pp : parts)
            {
                if (pp.second == nullptr) continue;
                if (st.label == pp.first + " lowest chord note")  note (st, pp.second->chordLowest);
                if (st.label == pp.first + " highest chord note") note (st, pp.second->chordHighest);
                const gb::PhraseProfile& q = *pp.second;
                if (st.label == pp.first + " stroke: down")      note (st, q.strokeDown);
                if (st.label == pp.first + " stroke: up")        note (st, q.strokeUp);
                if (st.label == pp.first + " stroke: palm mute") note (st, q.strokePalm);
                if (st.label == pp.first + " stroke: down hit")  note (st, q.strokeHitDown);
                if (st.label == pp.first + " stroke: up hit")    note (st, q.strokeHitUp);
                if (st.label == pp.first + " stroke: stop")      note (st, q.strokeStop);
            }
        }
    }
    if (changed.isEmpty())
    {
        error = "Nothing changed - nothing to save. Nudge a note first.";
        return true;
    }

    const std::string notesBlock = ("\"notes\": {\n" + entries.joinIntoString (",\n")
                                    + "\n  }").toStdString();

    const juce::File target (drumPath);
    const juce::File backup = target.getSiblingFile (target.getFileNameWithoutExtension()
                                                     + "-before-calibration.json");
    if (target.existsAsFile() && ! backup.existsAsFile())
        target.copyFileTo (backup);   // never destroy the shipped map

    {
        std::string e;
        if (! gb::spliceProfileBlock (target.getFullPathName().toStdString(),
                                      "notes", notesBlock, e))
        {
            error = juce::String (e);
            return false;
        }
    }

    // The drum map was only ever half the job. Every other part could be
    // nudged and auditioned in the calibrate list and then quietly discarded,
    // so a bass range corrected by ear never reached the file - which is how
    // MODO ended up being sent notes below the lowest one it can sound.
    juce::StringArray alsoSaved, failed;
    {
        const juce::ScopedLock sl (stateLock);

        const auto spliceInto = [&] (const std::string& path, const juce::String& what,
                                     const std::string& key, const std::string& block)
        {
            if (path.empty()) return;
            std::string e;
            if (gb::spliceProfileBlock (path, key, block, e)) alsoSaved.add (what);
            else                                             failed.add (what + ": " + e);
        };

        // Bass: the lowest note for the tuning this song is in. The others are
        // written back unchanged so the block stays complete.
        for (const CalibrationStep& st : steps)
        {
            if (st.label != "bass lowest note") continue;

            bassProfile.setLowestNoteFor (plan.bassTuning, st.note);

            std::string block = "\"lowest_note\": {\n";
            bool first = true;
            for (const auto& kv : bassProfile.allLowestNotes())
            {
                block += (first ? "" : ",\n") + std::string ("    \"") + kv.first
                       + "\": " + std::to_string (kv.second);
                first = false;
            }
            block += "\n  }";

            spliceInto (bassProfile.sourcePath, "bass range", "lowest_note", block);
        }

        for (const CalibrationStep& st : steps)
        {
            if (st.label != "bass highest note") continue;

            bassProfile.highestNote = st.note;
            spliceInto (bassProfile.sourcePath, "bass range", "highest_note",
                        "\"highest_note\": " + std::to_string (bassProfile.highestNote));
        }

        // Guitar and piano: the range their chords are voiced into.
        struct Zone { const char* low; const char* high; gb::PhraseProfile* p;
                      const char* what; bool present; };
        // THREE, not two. The second guitar was added to the step list yesterday
        // and not to this, so its steps played, showed a note, took a nudge -
        // and were thrown away on save. Silently: the screen said "saved".
        //
        // That is the fourth instance of one shape in two days, and this one was
        // written by the same commit that fixed the third. Adding a part means
        // walking every list that names parts by hand, and the way to stop
        // paying for it is the harness check below, which now fails if a part
        // can be calibrated but not saved.
        const Zone zones[3] = {
            { "guitar lowest chord note",   "guitar highest chord note",   &guitarProfile,
              "guitar range",   haveGuitar },
            { "guitar 2 lowest chord note", "guitar 2 highest chord note", &guitar2Profile,
              "guitar 2 range", haveGuitar2 },
            { "piano lowest chord note",    "piano highest chord note",    &pianoProfile,
              "piano range",    havePiano },
        };

        for (const Zone& z : zones)
        {
            if (! z.present) continue;

            if (z.p->strokeMode)
            {
                const juce::String part = juce::String (z.low).upToFirstOccurrenceOf (" lowest", false, false);
                for (const CalibrationStep& st : steps)
                {
                    if (st.label == part + " stroke: down")      z.p->strokeDown    = st.note;
                    if (st.label == part + " stroke: up")        z.p->strokeUp      = st.note;
                    if (st.label == part + " stroke: palm mute") z.p->strokePalm    = st.note;
                    if (st.label == part + " stroke: down hit")  z.p->strokeHitDown = st.note;
                    if (st.label == part + " stroke: up hit")    z.p->strokeHitUp   = st.note;
                    if (st.label == part + " stroke: stop")      z.p->strokeStop    = st.note;
                }
                spliceInto (z.p->sourcePath, juce::String (z.what).replace ("range", "strokes"),
                            "strokes", z.p->strokesJson());
                // Walking the strokes by ear IS the verification Guitar Strum's
                // map is waiting for.
                if (z.p->needsVerification)
                {
                    z.p->needsVerification = false;
                    spliceInto (z.p->sourcePath, z.what, "needs_verification", "\"needs_verification\": false");
                }
                continue;
            }

            for (const CalibrationStep& st : steps)
            {
                if (st.label == z.low)  z.p->chordLowest  = st.note;
                if (st.label == z.high) z.p->chordHighest = st.note;
            }

            if (z.p->chordHighest < z.p->chordLowest)
                std::swap (z.p->chordLowest, z.p->chordHighest);

            spliceInto (z.p->sourcePath, z.what, "chord_zone",
                        "\"chord_zone\": { \"lowest_note\": "
                          + std::to_string (z.p->chordLowest)
                          + ", \"highest_note\": " + std::to_string (z.p->chordHighest) + " }");

            // Walking this screen IS the verification the flag is asking for,
            // so saving clears it. Without this an instrument stayed "unverified"
            // after being calibrated, and the warning at the bottom of the song
            // screen went on naming profiles that had just been checked by hand
            // - which is how a warning stops being read.
            if (z.p->needsVerification)
            {
                z.p->needsVerification = false;
                spliceInto (z.p->sourcePath, z.what, "needs_verification",
                            "\"needs_verification\": false");
            }
        }

        calibrationEdited = false;
    }

    if (! failed.isEmpty())
        error = "Saved, but " + failed.joinIntoString ("; ");
    else
    {
        juce::String what = changed.isEmpty() ? juce::String ("no drum notes changed")
                                              : changed.joinIntoString (", ");
        if (! alsoSaved.isEmpty())
            what += ".  Also saved the " + alsoSaved.joinIntoString (", ");
        error = "Saved: " + what + ".";
    }

    reloadPlan();
    return true;
}

//==============================================================================
// Song structure editing

int GhostbandProcessor::getSectionCount() const
{
    const juce::ScopedLock sl (stateLock);
    return static_cast<int> (plan.sections.size());
}

GhostbandProcessor::SectionEdit GhostbandProcessor::getSectionEdit (int index) const
{
    const juce::ScopedLock sl (stateLock);
    SectionEdit e;
    if (index < 0 || index >= static_cast<int> (plan.sections.size()))
        return e;

    const gb::SectionPlan& s = plan.sections[static_cast<size_t> (index)];
    e.name      = s.name;
    e.bars      = s.bars;
    e.intensity = s.intensity;
    e.feel      = s.feel;
    e.fill      = s.fill;
    e.lead      = s.lead;
    e.drums     = s.playsDrums;
    e.bass      = s.playsBass;
    e.guitar    = s.playsGuitar;
    e.guitar2   = s.playsGuitar2;
    e.piano     = s.playsPiano;

    juce::StringArray chords;
    for (const std::string& c : s.chords) chords.add (c);
    e.chords = chords.joinIntoString (" ");

    return e;
}

void GhostbandProcessor::applySectionEdit (int index, const SectionEdit& edit)
{
    {
        const juce::ScopedLock sl (stateLock);
        if (index < 0 || index >= static_cast<int> (plan.sections.size()))
            return;

        gb::SectionPlan& s = plan.sections[static_cast<size_t> (index)];
        s.name      = edit.name.trim().toStdString();
        s.bars      = juce::jlimit (1, 512, edit.bars);
        s.intensity = juce::jlimit (0.0, 1.0, edit.intensity);
        s.feel      = edit.feel.toStdString();
        s.fill      = edit.fill.toStdString();
        s.lead      = edit.lead.toStdString();

        s.playsDrums   = edit.drums;
        s.playsBass    = edit.bass;
        s.playsGuitar  = edit.guitar;
        s.playsGuitar2 = edit.guitar2;
        s.playsPiano   = edit.piano;

        // Note what this line now does that it did not before. Until the editor
        // had a toggle for it, playsGuitar2 was deliberately NOT written here -
        // four toggles writing five flags would have cleared the fifth, and
        // renaming a section would have deleted its solo. It is written now
        // because there is finally a control that means it.

        // The role drives which progression families and phrases get drawn, and
        // it is inferred from the name - so renaming a section to "chorus"
        // genuinely makes it behave like one.
        s.role = gb::inferRole (s.name);

        s.chords.clear();
        for (const juce::String& c : juce::StringArray::fromTokens (edit.chords, " ,", ""))
            if (c.trim().isNotEmpty())
                s.chords.push_back (c.trim().toStdString());
    }

    planDirty = true;
    regenerate();
}

void GhostbandProcessor::addSection (int afterIndex)
{
    {
        const juce::ScopedLock sl (stateLock);

        gb::SectionPlan s;
        // Copy the neighbour rather than starting from defaults: a new section
        // is nearly always a variation on the one before it.
        if (afterIndex >= 0 && afterIndex < static_cast<int> (plan.sections.size()))
            s = plan.sections[static_cast<size_t> (afterIndex)];

        s.name   = s.name.empty() ? "section" : s.name + " copy";
        s.role   = gb::inferRole (s.name);
        s.reroll = 0;

        const size_t at = static_cast<size_t> (juce::jlimit (0, static_cast<int> (plan.sections.size()),
                                                             afterIndex + 1));
        plan.sections.insert (plan.sections.begin() + static_cast<std::ptrdiff_t> (at), s);
    }

    planDirty = true;
    regenerate();
}

void GhostbandProcessor::deleteSection (int index)
{
    {
        const juce::ScopedLock sl (stateLock);
        // A song with no sections cannot render, so the last one stays.
        if (plan.sections.size() <= 1) return;
        if (index < 0 || index >= static_cast<int> (plan.sections.size())) return;
        plan.sections.erase (plan.sections.begin() + static_cast<std::ptrdiff_t> (index));
    }

    planDirty = true;
    regenerate();
}

void GhostbandProcessor::moveSection (int index, int delta)
{
    {
        const juce::ScopedLock sl (stateLock);
        const int count = static_cast<int> (plan.sections.size());
        const int to = index + delta;
        if (index < 0 || index >= count || to < 0 || to >= count) return;
        std::swap (plan.sections[static_cast<size_t> (index)],
                   plan.sections[static_cast<size_t> (to)]);
    }

    planDirty = true;
    regenerate();
}

juce::String GhostbandProcessor::planAsText() const
{
    const juce::ScopedLock sl (stateLock);
    return juce::String (plan.toJson());
}

bool GhostbandProcessor::savePlan (const juce::File& target, juce::String& error)
{
    if (target == juce::File())
    {
        error = "No file to save to.";
        return false;
    }

    const juce::String text = planAsText();

    // Never overwrite a file without leaving the previous version behind - but
    // not beside it. Written as a sibling, the backup turned up in Load plan as
    // a song in its own right, so the list offered "demo band" and "demo band
    // previous" and nothing explained which was which. It goes in a backups
    // folder now, where it is still one click away and is not a preset.
    if (target.existsAsFile())
    {
        const juce::File backups = target.getParentDirectory().getChildFile ("backups");
        backups.createDirectory();
        target.copyFileTo (backups.getChildFile (target.getFileNameWithoutExtension()
                                                 + "-previous.json"));
    }

    if (! target.getParentDirectory().exists())
        target.getParentDirectory().createDirectory();

    if (! target.replaceWithText (text))
    {
        error = "Could not write " + target.getFullPathName();
        return false;
    }

    {
        const juce::ScopedLock sl (stateLock);
        planFile = target;
    }

    planDirty = false;
    stateChanged.sendChangeMessage();
    return true;
}

int GhostbandProcessor::getKeyPitchClass() const
{
    const juce::ScopedLock sl (stateLock);
    bool ok = false;
    const int base = gb::pitchClassFromName (plan.key, ok);
    return ((((ok ? base : 4) + plan.transpose) % 12) + 12) % 12;
}

void GhostbandProcessor::setKeyPitchClass (int pitchClass)
{
    {
        const juce::ScopedLock sl (stateLock);
        bool ok = false;
        const int base = gb::pitchClassFromName (plan.key, ok);
        plan.transpose = (((pitchClass - (ok ? base : 4)) % 12) + 12) % 12;
    }
    regenerate();
}

juce::String GhostbandProcessor::getMode() const
{
    const juce::ScopedLock sl (stateLock);
    return juce::String (plan.mode);
}

void GhostbandProcessor::setMode (const juce::String& mode)
{
    {
        const juce::ScopedLock sl (stateLock);
        plan.mode = mode.toStdString();
    }
    planDirty = true;
    regenerate();
}

juce::String GhostbandProcessor::getStyle() const
{
    const juce::ScopedLock sl (stateLock);
    return juce::String (plan.style);
}

void GhostbandProcessor::setStyle (const juce::String& style)
{
    {
        const juce::ScopedLock sl (stateLock);
        plan.style = style.toStdString();
    }
    regenerate();
}

void GhostbandProcessor::setPlanBpm (double bpm)
{
    // Clamped rather than trusted. A zero would divide by itself in the tick
    // maths and a wild value would render a song hours long.
    const double wanted = juce::jlimit (20.0, 300.0, bpm);

    {
        const juce::ScopedLock sl (stateLock);
        if (std::abs (plan.bpm - wanted) < 0.001)
            return;
        plan.bpm = wanted;
    }

    regenerate();
}

juce::String GhostbandProcessor::getBassTuning() const
{
    const juce::ScopedLock sl (stateLock);
    return juce::String (plan.bassTuning);
}

void GhostbandProcessor::setBassTuning (const juce::String& tuning)
{
    {
        const juce::ScopedLock sl (stateLock);
        plan.bassTuning = tuning.toStdString();
    }
    regenerate();
}

void GhostbandProcessor::reloadPlan()
{
    GB_WORK ("reload plan");
    logChange ("song re-read from disk");
    const juce::File current = getPlanFile();

    if (current.existsAsFile())
        loadPlan (current);
    else
        loadBuiltInPlan();
}


//==============================================================================
// The dice.

bool GhostbandProcessor::canUndoTheDice() const
{
    const juce::ScopedLock sl (stateLock);
    return diceUndoJson.isNotEmpty();
}

bool GhostbandProcessor::rollTheDice (bool alsoNewSong)
{
    GB_WORK ("dice");

    if (! rememberForUndo())
        return false;

    juce::Random r;   // seeded from the clock: the dice is the one thing here
                      // that is deliberately not reproducible

    if (alsoNewSong)
    {
        // A different song first, then rolled. Only the shipped presets - a
        // song the owner wrote is not something to replace by accident.
        const juce::File dir = bundledPlansFolder();
        auto files = dir.findChildFiles (juce::File::findFiles, false, "*.json");

        if (! files.isEmpty())
        {
            const juce::File pick = files[r.nextInt (files.size())];

            // Straight to loadPlan, which clears the dirty flag and validates.
            // The undo snapshot above was taken first, so this is recoverable.
            loadPlan (pick);
        }
    }

    {
        const juce::ScopedLock sl (stateLock);
        if (plan.sections.empty())
            return false;

        // ---- the dials ----
        // Full range, because all three are musical everywhere in it and the
        // extremes are where the surprises are.
        complexity.store (0.10 + r.nextDouble() * 0.85);
        humanize.store   (0.05 + r.nextDouble() * 0.80);
        fills.store      (r.nextDouble());

        // INTUITION ROLLS TOO, but not across the whole range. Both ends of
        // this dial are real sounds, and neither is where a random song wants
        // to live: nought is a band that never once plays what it feels like,
        // and one is a band that never plays the obvious thing, which is just
        // as tiring. A quarter either side of the middle is a different
        // disposition rather than a different species.
        intuition.store  (0.25 + r.nextDouble() * 0.50);

        seed.store (1 + r.nextInt (999998));

        // ---- the tempo ----
        // A NUDGE, not a redraw. The song was written at a tempo that suits its
        // feel; moving it a quarter either way is a different mood, and moving
        // it to 212 from 68 is a different song badly played.
        const double was = plan.bpm > 0.0 ? plan.bpm : 120.0;
        plan.bpm = juce::jlimit (50.0, 220.0, was * (0.78 + r.nextDouble() * 0.46));

        // ---- the key ----
        // Anywhere. Transposing is free and every key is as good as another.
        static const char* keys[12] = { "C", "C#", "D", "D#", "E", "F",
                                        "F#", "G", "G#", "A", "A#", "B" };
        plan.key = keys[r.nextInt (12)];

        // ---- the mode ----
        // Minor-leaning, because this is a rock and metal engine and a random
        // walk through every church mode mostly produces songs that sound like
        // a mistake. Phrygian dominant is in there because when it lands it is
        // the best thing the dice can do.
        static const char* modes[6] = { "natural_minor", "natural_minor", "dorian",
                                        "phrygian", "phrygian_dominant", "harmonic_minor" };
        plan.mode = modes[r.nextInt (6)];

        planDirty = true;
    }

    logChange (alsoNewSong ? "dice rolled, and a new song with it" : "dice rolled");

    regenerate();
    return true;
}

bool GhostbandProcessor::undoTheDice()
{
    GB_WORK ("undo dice");

    juce::String json;
    juce::File   file;
    int    s = 1;
    double c = 0.5, h = 0.5, f = 0.62, iq = 0.5;

    {
        const juce::ScopedLock sl (stateLock);
        if (diceUndoJson.isEmpty())
            return false;

        json = diceUndoJson;
        file = diceUndoFile;
        s = diceUndoSeed; c = diceUndoComplexity; h = diceUndoHumanize; f = diceUndoFills;
        iq = diceUndoIntuition;
    }

    gb::SongPlan restored;
    std::string error;

    if (! gb::SongPlan::parse (json.toStdString(), "before the dice", restored, error))
        return false;

    flushPending.store (true);
    rewindPending.store (true);

    {
        const juce::ScopedLock sl (stateLock);
        plan     = restored;
        planFile = file;

        complexity.store (c);
        humanize.store (h);
        fills.store (f);
        intuition.store (iq);
        seed.store (s);

        juce::String profileError;
        resolveProfiles (profileError);
        status.message = profileError;

        // ONE step. Pressing undo twice must not roll forward again, which is
        // what keeping the snapshot would do - and a dice with a redo is a
        // toggle, which is not what anybody means by a dice.
        diceUndoJson = {};
    }

    logChange ("dice undone");

    regenerate();
    return true;
}

void GhostbandProcessor::rerollSections (const std::vector<int>& indices)
{
    GB_WORK ("reroll");
    if (indices.empty())
        return;

    {
        const juce::ScopedLock sl (stateLock);
        for (int i : indices)
            if (i >= 0 && i < static_cast<int> (plan.sections.size()))
                ++plan.sections[static_cast<size_t> (i)].reroll;
    }

    regenerate();
}

void GhostbandProcessor::regenerate()
{
    GB_WORK ("regenerate");
    gb::SongPlan working;
    gb::DrumProfile workingKit;
    gb::BassProfile workingBass;
    gb::PhraseProfile workingGuitar, workingGuitar2, workingPiano, workingGuitarQuiet, workingGuitarPattern;
    bool withGuitar = false, withGuitar2 = false, withPiano = false, withGuitarQuiet = false, withGuitarPattern = false;

    {
        const juce::ScopedLock sl (stateLock);
        if (plan.sections.empty())
        {
            status.ok = false;
            status.message = "Load a plan to begin.";
            stateChanged.sendChangeMessage();
            return;
        }
        working       = plan;
        workingKit    = kit;
        workingBass   = bassProfile;
        workingGuitar  = guitarProfile;
        workingGuitarQuiet = guitarQuietProfile;
        withGuitarQuiet    = haveGuitarQuiet;
        workingGuitarPattern = guitarPatternProfile;
        withGuitarPattern    = haveGuitarPattern;
        workingGuitar2 = guitar2Profile;
        workingPiano   = pianoProfile;
        withGuitar     = haveGuitar;
        withGuitar2    = haveGuitar2;
        withPiano      = havePiano;
    }

    const gb::PhraseProfile* guitarPtr  = withGuitar  ? &workingGuitar  : nullptr;
    const gb::PhraseProfile* guitar2Ptr = withGuitar2 ? &workingGuitar2 : nullptr;
    const gb::PhraseProfile* pianoPtr   = withPiano   ? &workingPiano   : nullptr;

    working.complexity = complexity.load();
    for (int i = 0; i < 5; ++i) working.busy[i] = busyTrim[i].load();
    working.shredTrim  = shredTrim.load();
    working.soloClimb  = soloClimb.load();
    working.soloTheme  = soloTheme.load();
    working.soloTricks = soloTricks.load();
    working.humanize   = humanize.load();
    working.fills      = fills.load();
    working.intuition  = intuition.load();
    working.seed       = static_cast<unsigned> (std::max (1, seed.load()));

    // Generation is pure arithmetic and completes in well under a millisecond
    // for a song this size, so it runs on the message thread. When the AI
    // planner lands it will need a network call, and that will have to move to
    // a background thread - the sequence swap below is already built for it.
    const gb::RenderResult result = gb::renderPerformance (working, workingKit, workingBass,
                                                           guitarPtr, pianoPtr, guitar2Ptr);

    rebuildSequence (result, workingKit, workingBass, working, guitarPtr, pianoPtr, guitar2Ptr,
                     withGuitarQuiet && guitarPtr != nullptr ? &workingGuitarQuiet : nullptr,
                     withGuitarPattern && guitarPtr != nullptr ? &workingGuitarPattern : nullptr);

    {
        // For Export MIDI: the very performance just handed to the audio
        // thread, with the profiles it was rendered through.
        auto snap = std::make_shared<ExportSnapshot>();
        snap->result = result;
        snap->plan   = working;
        snap->kit    = workingKit;
        snap->bass   = workingBass;
        snap->guitar = workingGuitar;   snap->withGuitar  = guitarPtr  != nullptr;
        snap->guitar2 = workingGuitar2; snap->withGuitar2 = guitar2Ptr != nullptr;
        snap->piano  = workingPiano;    snap->withPiano   = pianoPtr   != nullptr;
        snap->guitarQuiet   = workingGuitarQuiet;   snap->withGuitarQuiet   = withGuitarQuiet   && guitarPtr != nullptr;
        snap->guitarPattern = workingGuitarPattern; snap->withGuitarPattern = withGuitarPattern && guitarPtr != nullptr;

        const juce::ScopedLock sl (stateLock);
        lastExport = std::move (snap);
        plan     = working;
        sections = result.sections;

        status.ok        = true;
        status.planName  = planFile.existsAsFile()
                             ? planFile.getFileNameWithoutExtension()
                             : juce::String (working.title) + "   (built-in)";
        status.bars      = result.totalBars;
        status.seconds   = result.durationSeconds;
        status.drumHits  = static_cast<int> (result.performance.drums.size());
        status.bassNotes = static_cast<int> (result.performance.bass.size());
        status.drumProfile   = workingKit.name;
        status.bassProfile   = workingBass.name;
        status.guitarProfile  = withGuitar  ? juce::String (workingGuitar.name)  : juce::String();
        status.guitar2Profile = withGuitar2 ? juce::String (workingGuitar2.name) : juce::String();
        status.pianoProfile  = withPiano  ? juce::String (workingPiano.name)  : juce::String();

        // The second guitar was missing from this list, so a song could warn
        // about nothing or stay silent about a profile nobody had checked.
        // Fifth place in this file where a list of parts was written before
        // guitar 2 existed and never revisited.
        status.unverifiedProfiles = workingKit.needsVerification
                                 || workingBass.needsVerification
                                 || (withGuitar  && workingGuitar.needsVerification)
                                 || (withGuitar2 && workingGuitar2.needsVerification)
                                 || (withPiano   && workingPiano.needsVerification);

        status.headline = juce::String (working.key) + " " + juce::String (working.mode).replace ("_", " ")
                        + "   " + juce::String (working.bpm, 0) + " bpm   "
                        + juce::String (working.timeSigNumerator) + "/"
                        + juce::String (working.timeSigDenominator) + "   "
                        + juce::String (working.style).replace ("_", " ");

        status.message = status.unverifiedProfiles
                       ? "Profiles are unverified - calibrate before trusting the mapping."
                       : juce::String();

        // HERE rather than only in loadPlan, because the song can be changed
        // without being loaded. Editing a chord in the structure editor or in
        // the strip under the grid goes straight to regenerate, and warnings
        // computed at load time would then describe the song as it was when it
        // was opened - which is worse than none, because they would be wrong
        // about the thing somebody had just typed.
        //
        // Cheap: it walks the sections comparing a few strings, against a
        // regenerate that renders the whole song in about a millisecond.
        status.planWarnings.clear();
        for (const std::string& w : working.faults())
            status.planWarnings.add (juce::String (w));
    }

    // The instruments behind the parts may have just changed, and the knobs are
    // wherever the user left them. Tell the instruments now rather than waiting
    // for somebody to move a knob before the mix is what the screen says it is.
    refreshLevels();

    stateChanged.sendChangeMessage();
}

void GhostbandProcessor::rebuildSequence (const gb::RenderResult& result,
                                          const gb::DrumProfile& kitToUse,
                                          const gb::BassProfile& bassToUse,
                                          const gb::SongPlan& planToUse,
                                          const gb::PhraseProfile* guitarToUse,
                                          const gb::PhraseProfile* pianoToUse,
                                          const gb::PhraseProfile* guitar2ToUse,
                                          const gb::PhraseProfile* guitarQuietToUse,
                                          const gb::PhraseProfile* guitarPatternToUse)
{
    // Reuse the exact same profile rendering the CLI uses, then flatten the two
    // tracks into one time-ordered stream the audio thread can walk. The
    // profiles arrive as arguments rather than being read off the members,
    // which would be an unlocked read of state the message thread can change.
    gb::MidiTrack drums, bass;
    kitToUse.render (result.performance.drums, drums);
    kitToUse.controls.render (result.performance.drumControls, kitToUse.channel, 0, drums);

    bassToUse.render (result.performance.bass, bass, planToUse.bassTuning);
    bassToUse.controls.render (result.performance.bassControls, bassToUse.channel,
                               bassToUse.keyswitchLeadTicks, bass);

    std::vector<TimedMessage> built;
    built.reserve (drums.events.size() + bass.events.size());

    auto append = [&built] (const gb::MidiTrack& track)
    {
        for (const gb::MidiEvent& e : track.events)
        {
            if (e.bytes.empty() || e.bytes[0] == 0xFF)
                continue;   // meta events are for files, not for a live stream

            TimedMessage tm;
            tm.tick    = e.tick;
            tm.order   = e.order;
            tm.message = juce::MidiMessage (e.bytes.data(), static_cast<int> (e.bytes.size()));
            built.push_back (tm);
        }
    };

    append (drums);
    append (bass);

    // A part counts as present if it has chords OR a lead line. Testing chords
    // alone dropped any part that only ever solos - and a soloing part has no
    // chords by design, one player cannot comp and solo at once. A plan whose
    // guitar solos the whole way through played no guitar at all here, while
    // the CLI rendered it perfectly.
    const auto appendPart = [&append] (const gb::PhraseProfile* profile,
                                       const gb::PhrasePart& part)
    {
        if (profile == nullptr || (part.chords.empty() && part.lead.empty()))
            return;

        gb::MidiTrack t;
        profile->render (part, t);
        append (t);
    };

    // Guitar 1 on its instruments, when the song has more than one.
    if (guitarQuietToUse != nullptr || guitarPatternToUse != nullptr)
    {
        gb::PhrasePart mainPart, quietPart, patternPart;
        gb::splitGuitar (result.performance.guitar, mainPart, quietPart, patternPart);
        appendPart (guitarToUse,        mainPart);
        appendPart (guitarQuietToUse,   quietPart);
        appendPart (guitarPatternToUse, patternPart);
    }
    else
        appendPart (guitarToUse,  result.performance.guitar);
    appendPart (guitar2ToUse, result.performance.guitar2);
    appendPart (pianoToUse,   result.performance.piano);

    std::stable_sort (built.begin(), built.end(),
                      [] (const TimedMessage& a, const TimedMessage& b)
                      {
                          if (a.tick != b.tick) return a.tick < b.tick;
                          return a.order < b.order;
                      });

    const int endTick = result.performance.totalTicks;

    std::vector<SectionRange> ranges;
    ranges.reserve (result.sections.size());
    for (const gb::SectionReport& s : result.sections)
        ranges.push_back ({ s.startTick, s.endTick });

    // Which sections guitar 2 answers in, for its background level.
    std::vector<char> fillsBySection;
    fillsBySection.reserve (result.sections.size());
    for (const gb::SectionReport& s : result.sections)
        fillsBySection.push_back (s.guitar2Feel.rfind ("fills", 0) == 0 ? 1 : 0);

    const int beat = std::max (1, gb::kPPQ * 4 / std::max (1, planToUse.timeSigDenominator));
    const int bar  = beat * std::max (1, planToUse.timeSigNumerator);

    // The state keys each phrase instrument uses, grouped so a jump replays
    // the latest of each group (2026-10-02 audit: it replayed the latest key
    // of any kind at velocity 100 - a fret squeak, or Hydra's hand put on the
    // wrong fret, since that key's velocity IS the fret).
    std::vector<signed char> groups (16 * 128, -1);
    for (const gb::PhraseProfile* p : { guitarToUse, guitar2ToUse, pianoToUse, guitarQuietToUse, guitarPatternToUse })
    {
        if (p == nullptr || p->channel < 1 || p->channel > 16) continue;
        for (int n = 0; n < 128; ++n)
        {
            if (n == p->slideKeyswitch || n == p->fretNoiseKey || n == p->slideNoteKey || n == p->thrashNoteKey)
                continue;   // these SOUND; replaying one is a noise, not a state
            const bool picking = n == p->pickUpKey || n == p->pickDownKey
                              || n == p->pickAlternateKey || n == p->pickEconomyKey;
            const auto kind = p->switchKind (n);
            if (! picking && kind == gb::PhraseProfile::SwitchKind::None) continue;
            groups[static_cast<size_t> ((p->channel - 1) * 128 + n)]
                = static_cast<signed char> (picking ? 5 : static_cast<int> (kind));
        }
    }

    {
        const juce::SpinLock::ScopedLockType lock (sequenceLock);
        replayGroup.swap (groups);
        sequence.swap (built);
        sectionRanges.swap (ranges);
        sectionGuitar2Fills.swap (fillsBySection);
        sequenceEndTick = endTick;
        barTicks = bar;
    }
    sequenceReplaced.store (true);

    // Published for the audio thread, which can no longer read the plan itself.
    // Here because every path that changes the tempo ends in a regenerate.
    planBpmForAudio.store (planToUse.bpm);
    publishSongTempo (planToUse.bpm);
    drumChannelForAudio.store (kit.channel);

    // And for the interface, which asks how long a beat is thirty times a
    // second. Both halves of that answer are in hand right here; working it out
    // later from two separately locked values was where they could disagree.
    beatTicksForUi.store (beat);
    barTicksForUi.store (bar);
}

//==============================================================================

// NOTES THE NEW SEQUENCE WILL NOT END. Called on the audio thread with the
// sequence lock held, once after each regenerate.
//
// A reroll, a new seed or a dial change swaps the sequence while notes are
// sounding, and their note-offs were in the sequence just replaced. Loading a
// song flushed everything; the other ways to regenerate did not, and the
// 2026-09-26 audit caught a hi-hat left held after a reroll. Flushing everything
// on every regenerate would chop the band on each dial nudge, so this is
// narrower: a sounding note is left alone if the new sequence releases it within
// two bars (before striking it again), and released now if not.
//
// Bounded for the audio thread: a handful of sounding notes, each scanned over
// at most two bars of events.
void GhostbandProcessor::releaseOrphanedNotes (juce::MidiBuffer& midi, double fromTick)
{
    const int from   = static_cast<int> (fromTick);
    const int window = std::max (1, barTicks) * 2;
    const auto begin = std::lower_bound (sequence.begin(), sequence.end(), from,
                                         [] (const TimedMessage& m, int t) { return m.tick < t; });

    for (int ch = 0; ch < 16; ++ch)
    {
        for (int note = 0; note < 128; ++note)
        {
            if (activeNoteCount[ch][note] == 0)
                continue;

            bool releasedAhead = false;
            for (auto it = begin; it != sequence.end() && it->tick < from + window; ++it)
            {
                const juce::MidiMessage& msg = it->message;
                if (msg.getChannel() != ch + 1 || ! msg.isNoteOnOrOff() || msg.getNoteNumber() != note)
                    continue;
                releasedAhead = msg.isNoteOff();     // the first event for this note decides
                break;
            }

            if (releasedAhead)
                continue;

            while (activeNoteCount[ch][note] > 0)
            {
                midi.addEvent (juce::MidiMessage::noteOff (ch + 1, note), 0);
                --activeNoteCount[ch][note];
            }
        }
    }
}

void GhostbandProcessor::sendAllNotesOff (juce::MidiBuffer& midi, int sampleOffset)
{
    // Explicit note-offs for everything currently sounding. All Notes Off is a
    // controller message and a great many instruments simply ignore it, so
    // leaning on it alone leaves notes hanging - the most audible failure this
    // plugin could have, and exactly what happened across a section jump.
    for (int ch = 0; ch < 16; ++ch)
    {
        for (int note = 0; note < 128; ++note)
        {
            while (activeNoteCount[ch][note] > 0)
            {
                midi.addEvent (juce::MidiMessage::noteOff (ch + 1, note), sampleOffset);
                --activeNoteCount[ch][note];
            }
        }
    }

    // Belt and braces for anything holding a note we did not start.
    for (int ch = 1; ch <= 16; ++ch)
    {
        // Centre the wheel. A stop in the middle of a bend leaves the
        // instrument transposed, and it stays that way through every later
        // note until something resets it - which reads as the plugin having
        // put the guitar out of tune, not as a stop landing awkwardly.
        midi.addEvent (juce::MidiMessage::pitchWheel (ch, 8192), sampleOffset);

        midi.addEvent (juce::MidiMessage::allNotesOff (ch), sampleOffset);
        midi.addEvent (juce::MidiMessage::allSoundOff (ch), sampleOffset);
    }
}

juce::String GhostbandProcessor::restrikesForTesting() const
{
    const juce::SpinLock::ScopedLockType lock (sequenceLock);

    int held[16][128] = {};
    int restrikes[16] = {};

    for (const TimedMessage& tm : sequence)
    {
        const juce::MidiMessage& m = tm.message;
        const int ch = m.getChannel() - 1;
        if (ch < 0 || ch >= 16)
            continue;

        if (m.isNoteOn())
        {
            if (held[ch][m.getNoteNumber()] > 0)
                ++restrikes[ch];
            ++held[ch][m.getNoteNumber()];
        }
        else if (m.isNoteOff() && held[ch][m.getNoteNumber()] > 0)
        {
            --held[ch][m.getNoteNumber()];
        }
    }

    juce::String out;
    for (int ch = 0; ch < 16; ++ch)
        if (restrikes[ch] > 0)
            out << "ch " << (ch + 1) << ": " << restrikes[ch] << "   ";
    return out.trim();
}

void GhostbandProcessor::processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midi)
{
    // Timed from the first line to every return, so the figure is everything
    // this block cost - see noteAudioWork.
    struct TimeThisBlock
    {
        GhostbandProcessor& p;
        const juce::int64 start = juce::Time::getHighResolutionTicks();
        ~TimeThisBlock() { p.noteAudioWork (juce::Time::getHighResolutionTicks() - start); }
    } timeThisBlock { *this };

    checkForDropout (timeThisBlock.start, buffer.getNumSamples());

    juce::ScopedNoDenormals noDenormals;

    // Audio passes through untouched; only spare output channels get cleared.
    for (int ch = getTotalNumInputChannels(); ch < getTotalNumOutputChannels(); ++ch)
        buffer.clear (ch, 0, buffer.getNumSamples());

    // Ghostband produces MIDI rather than forwarding it. Anything arriving on
    // the input is dropped for now; live following will consume it later.
    midi.clear();

    // Diagnostic only, and relaxed on purpose - see the declaration. It is what
    // lets the editor say "audio kept running while the window was stuck"
    // rather than leaving that as the owner's impression.
    audioBlocks.fetch_add (1, std::memory_order_relaxed);
    audioSamples.fetch_add ((juce::uint64) juce::jmax (0, buffer.getNumSamples()), std::memory_order_relaxed);

    const int numSamples = buffer.getNumSamples();
    if (numSamples <= 0)
        return;

    // Auditioned notes are emitted regardless of transport state, because
    // calibration has to work with the host stopped. Try-locked, so a missed
    // block just delays a note nobody is timing.
    {
        const juce::SpinLock::ScopedTryLockType auditions (auditionLock);
        if (auditions.isLocked() && ! pendingAuditions.empty())
        {
            for (size_t i = 0; i < pendingAuditions.size(); )
            {
                PendingMessage& p = pendingAuditions[i];
                if (p.samplesUntil < numSamples)
                {
                    midi.addEvent (p.message, juce::jmax (0, p.samplesUntil));
                    pendingAuditions.erase (pendingAuditions.begin()
                                            + static_cast<std::ptrdiff_t> (i));
                }
                else
                {
                    p.samplesUntil -= numSamples;
                    ++i;
                }
            }
        }
    }

    // Guitar 2's level while the band is NOT playing (stopped, paused,
    // calibrating): the knob's own value, through the one sender.
    g2SamplesSinceSend = std::min (g2SamplesSinceSend + numSamples, 1 << 28);
    // Only when the KNOB moves (or a restatement asks): stopping the band is
    // not a reason to say anything - once stopped, Ghostband is quiet.
    if (! transportRunning.load())
    {
        const int full = g2LevelFull.load();
        if ((full != g2LastFullSeen || g2LevelDirty.load())
            && sendGuitar2Level (midi, full, 0, false))
            g2LastFullSeen = full;
        else if (g2LastFullSeen < 0)
            g2LastFullSeen = full;
    }
    else
    {
        g2LastFullSeen = g2LevelFull.load();
    }

    // THE LEVELS AGAIN, 3 and 8 seconds after audio starts: a fresh GP5 load
    // brings the instruments up after Ghostband's first word, and they would
    // otherwise sit at their presets' volume until a dial moved.
    if (startupRestates < 2)
    {
        samplesSinceStart += numSamples;
        const double due = (startupRestates == 0 ? 3.0 : 8.0) * juce::jmax (8000.0, getSampleRate());
        if (static_cast<double> (samplesSinceStart) >= due)
        {
            const juce::SpinLock::ScopedTryLockType levels (auditionLock);
            if (levels.isLocked())
            {
                for (const juce::MidiMessage& m : levelMessages)
                    if (! isGuitar2Level (m))
                        midi.addEvent (m, 0);
                g2LevelDirty.store (true);   // guitar 2's from its one sender
                ++startupRestates;
            }
        }
    }

    // While calibrating, the song stays silent - otherwise the part you are
    // trying to identify is buried under a full band.
    if (calibrating.load())
    {
        if (wasPlaying)
        {
            sendAllNotesOff (midi, 0);
            wasPlaying = false;
        }
        return;
    }

    const juce::SpinLock::ScopedTryLockType lock (sequenceLock);
    if (! lock.isLocked())
    {
        lockMissBlocks.fetch_add (1, std::memory_order_relaxed);
        return;
    }

    juce::AudioPlayHead* ph = getPlayHead();
    if (ph == nullptr)
        return;

    const auto pos = ph->getPosition();
    if (! pos.hasValue())
        return;

    // A song swapped in under a running playhead leaves the old one's notes
    // with nothing to stop them. Release them before the new song starts.
    if (flushPending.exchange (false))
        sendAllNotesOff (midi, 0);

    if (rewindPending.exchange (false))
    {
        // A jump queued in the song before belongs to it (2026-10-02 audit: a
        // section or bar queued just before a load fired in the NEW song).
        queuedSection.store (-1);
        queuedBarTick.store (-1);
        planTick = 0.0;
        nextExpectedTick = -1.0;
        jumpOffset = 0.0;
        activeSection.store (-1);
    }

    // Paused is Ghostband's own stop, not the host's. The host transport is
    // often left running all session, so stopping the band and stopping the
    // host are not the same action.
    if (paused.load())
    {
        if (wasPlaying)
        {
            sendAllNotesOff (midi, 0);
            wasPlaying = false;
            transportRunning.store (false);
            activeSection.store (-1);
        }
        return;
    }

    if (! pos->getIsPlaying())
    {
        if (wasPlaying)
        {
            sendAllNotesOff (midi, 0);
            wasPlaying = false;
            nextExpectedTick = -1.0;
            planTick = 0.0;
            transportRunning.store (false);
            activeSection.store (-1);
        }
        return;
    }

    if (! wasPlaying)
    {
        wasPlaying = true;
        nextExpectedTick = -1.0;   // fresh start: trust the host's position
        jumpOffset = 0.0;          // and start the song from the top
        levelsPending.store (true);
    }

    // Restate the levels at the top of a run, so an instrument that was
    // reloaded or reset since the last change still gets them.
    if (levelsPending.exchange (false))
    {
        g2LevelDirty.store (true);   // the restatement below is the knob's level; re-apply the section's
        const juce::SpinLock::ScopedTryLockType levels (auditionLock);
        if (levels.isLocked())
        {
            // Whatever sendLevels last decided, which is the taught volume
            // control for a part that has one and CC 7 only as a fallback.
            // This used to send CC 7 on four hard-coded channels, so an
            // instrument reached through a taught control was never told the
            // knob position until somebody moved the knob - the mix was wrong
            // from the moment the song started until it was touched.
            for (const juce::MidiMessage& m : levelMessages)
                if (! isGuitar2Level (m))
                    midi.addEvent (m, 0);
        }
    }

    if (sequence.empty())
        return;

    // Which clock the song runs on. The plan's tempo is the one it was written
    // at; the host's is whatever the rackspace happens to be set to, and having
    // to match those by hand for every song is the thing this avoids.
    const bool   ownClock = usePlanTempo.load();
    const double hostBpmNow = pos->getBpm().orFallback (120.0);

    double bpm = hostBpmNow;
    if (ownClock)
    {
        // An ATOMIC, not stateLock. The audio thread must never block on a lock
        // the message thread can hold: it inverts priority at best, and here it
        // was half of an outright deadlock, because this sits inside the
        // sequenceLock the message thread also wants.
        //
        // The value is published whenever the plan changes, which is the only
        // time it can move.
        const double planned = planBpmForAudio.load();
        if (planned > 0.0)
            bpm = planned;
    }

    const double ppq = pos->getPpqPosition().orFallback (0.0);
    const double sr  = getSampleRate();

    // Falling back to a guessed sample rate here would not fail loudly - it
    // would play the whole song at the wrong speed against the host's timeline
    // and drift a little further out of step every block. Silence is the honest
    // answer until the host has told us the rate.
    if (bpm <= 0.0 || sr <= 0.0)
        return;

    const double samplesPerTick = (60.0 / (bpm * gb::kPPQ)) * sr;
    if (samplesPerTick <= 0.0)
        return;

    const double blockTicks = numSamples / samplesPerTick;

    // On its own clock there is no host position to read: the song simply
    // advances a block's worth of ticks at the plan's tempo each time round.
    const double hostTick = ownClock ? planTick : ppq * gb::kPPQ;
    if (ownClock)
        planTick += blockTicks;

    // Stitch consecutive blocks to where the last one ended. Computing both
    // edges from the host's ppq independently lets rounding make one block's
    // end overlap the next block's start, which emits the note sitting on that
    // boundary twice - and then its note-off only once, so the note hangs.
    // A jump larger than a block means the host seeked or looped, and then the
    // host's own position is the only trustworthy answer.
    double windowStart = hostTick;
    if (nextExpectedTick >= 0.0)
    {
        const double gap = std::abs (hostTick - nextExpectedTick);
        diagnostics.worstGap = std::max (diagnostics.worstGap, gap);
        if (gap < blockTicks * 0.5)
            windowStart = nextExpectedTick;
        else
        {
            ++diagnostics.stitchMisses;

            // On the HOST's clock a jump is the host seeking or looping, and the
            // notes sounding at that moment have their note-offs in the stretch
            // being skipped - they would hang, and a loop adds another unreleased
            // note-on every pass (audit B-4, 2026-11-28). Release them. On the
            // plan's own clock the position never jumps, so this never fires.
            if (! ownClock)
                sendAllNotesOff (midi, 0);
        }
    }
    ++diagnostics.blocks;

    nextExpectedTick = windowStart + blockTicks;

    transportRunning.store (true);

    // Always the host's, because this is what the UI reports and reporting the
    // plan's tempo back to the user as "the host tempo" would say nothing.
    hostBpm.store (hostBpmNow);

    // Song position is the host position shifted by whatever section jumps have
    // happened. Everything below works in song time.
    double songStart = windowStart + jumpOffset;
    const double songEnd = songStart + blockTicks;

    if (sequenceReplaced.exchange (false))
        releaseOrphanedNotes (midi, songStart);

    // Emits the sequence over a span of song time, placing each event relative
    // to a given sample position. Split spans are how a mid-block jump works.
    auto emitSpan = [&] (double fromTick, double toTick, double sampleAtFrom)
    {
        // Binary search rather than a running cursor, so scrubbing, looping and
        // jumping are all handled without any state that can fall out of sync.
        auto it = std::lower_bound (sequence.begin(), sequence.end(), fromTick,
                                    [] (const TimedMessage& m, double t) { return m.tick < t; });

        for (; it != sequence.end() && it->tick < toTick; ++it)
        {
            const int offset = juce::jlimit (0, numSamples - 1,
                                             static_cast<int> (sampleAtFrom
                                                 + (it->tick - fromTick) * samplesPerTick));
            midi.addEvent (it->message, offset);
            ++diagnostics.eventsEmitted;

            const int ch = it->message.getChannel() - 1;
            if (ch >= 0 && ch < 16)
            {
                const int note = it->message.getNoteNumber();
                if (note >= 0 && note < 128)
                {
                    if (it->message.isNoteOn() && activeNoteCount[ch][note] < 255)
                        ++activeNoteCount[ch][note];
                    else if (it->message.isNoteOff() && activeNoteCount[ch][note] > 0)
                        --activeNoteCount[ch][note];
                }
            }
        }
    };

    const int queued    = queuedSection.load();
    const int queuedBar = queuedBarTick.load();
    const bool toSection = queued >= 0 && queued < static_cast<int> (sectionRanges.size());
    const bool toBar     = ! toSection && queuedBar >= 0 && ! sectionRanges.empty()
                           && queuedBar < sectionRanges.back().endTick;
    if (queuedBar >= 0 && ! toBar && ! toSection)
        queuedBarTick.store (-1);   // past the end of this song: nothing to jump to
    const bool jumpPending = (toSection || toBar) && barTicks > 0;

    if (jumpPending)
    {
        // Land on the next bar line so the band never falls off the beat. If the
        // block already starts exactly on one, go immediately.
        double boundary = std::ceil (songStart / barTicks) * barTicks;

        if (boundary < songEnd)
        {
            const double sampleAtBoundary = (boundary - songStart) * samplesPerTick;

            // A jump queued before the song's first tick has been played would
            // leave tick 0 behind for good, and with it every control sent
            // ONCE per song (the Archetype preset): the amp then kept the
            // previous song's preset all the way through (audit B-9, 2026-11-28).
            // Say the controllers at tick 0 first. Only controllers: a note at
            // tick 0 is about to be cut by the jump anyway.
            if (songStart < 1.0)
                for (const TimedMessage& t : sequence)
                {
                    if (t.tick > 0) break;
                    if (t.message.isController())
                        midi.addEvent (t.message, 0);
                }

            emitSpan (songStart, boundary, 0.0);

            // Cut every sounding note before moving, or anything ringing across
            // the seam hangs for the rest of the song.
            sendAllNotesOff (midi, juce::jlimit (0, numSamples - 1,
                                                 static_cast<int> (sampleAtBoundary)));

            const double target = toSection
                                    ? static_cast<double> (sectionRanges[static_cast<size_t> (queued)].startTick)
                                    : static_cast<double> ((queuedBar / barTicks) * barTicks);
            jumpOffset += target - boundary;

            // Landing MID-SECTION skips whatever the section set up at its
            // start - an articulation, a latched key, a pickup, the pick
            // direction - so the latest of each before the target is said
            // again first. A section start needs none of it: it sets its own.
            if (toBar)
                restateBefore (static_cast<int> (target), midi,
                               juce::jlimit (0, numSamples - 1, static_cast<int> (sampleAtBoundary)), numSamples);

            emitSpan (target, target + (songEnd - boundary), sampleAtBoundary);

            queuedSection.store (-1);
            queuedBarTick.store (-1);
            songStart = target;   // for the reporting below

            const int tickNow = static_cast<int> (target);
            playbackTick.store (tickNow);
            int landedIn = queued;
            if (toBar)
                for (size_t i = 0; i < sectionRanges.size(); ++i)
                    if (tickNow >= sectionRanges[i].startTick && tickNow < sectionRanges[i].endTick)
                        { landedIn = static_cast<int> (i); break; }
            activeSection.store (landedIn);
            g2LevelDirty.store (true);   // guitar 2's level for where it landed
            return;
        }
    }

    // The song can END while the host keeps running, and it usually does - a
    // rackspace transport is left going for a whole set. The playhead used to
    // carry on sweeping into empty space past the last bar, which looks exactly
    // like the plugin still playing something you cannot hear.
    //
    // So it stops at the end and stays there until the host is rewound. The
    // flag is separate from the tick because "parked on the last bar" and
    // "playing the last bar" are different things and the interface has to be
    // able to say which.
    // The song ends at its last BAR LINE, not at its last MIDI event. The final
    // chord rings past the end - that is what a final chord does - and parking
    // the playhead on the last note-off puts it a bar beyond the music.
    const int musicalEnd = sectionRanges.empty()
                             ? sequenceEndTick
                             : static_cast<int> (sectionRanges.back().endTick);

    const bool finished = songStart >= musicalEnd;
    songFinished.store (finished);

    playbackTick.store (finished ? musicalEnd : static_cast<int> (songStart));

    int nowIn = -1;
    if (! finished)
        for (size_t i = 0; i < sectionRanges.size(); ++i)
            if (songStart >= sectionRanges[i].startTick && songStart < sectionRanges[i].endTick)
                { nowIn = static_cast<int> (i); break; }
    activeSection.store (nowIn);

    // Guitar 2's level for where the band is about to be. Looked up at the END
    // of this block, so a solo that starts inside it is already at full level
    // when its first note sounds rather than a block later.
    {
        const int cc = g2LevelCC.load();
        if (cc >= 0 && ! finished)
        {
            int ahead = -1;
            const double at = songEnd - 1.0;
            for (size_t i = 0; i < sectionRanges.size(); ++i)
                if (at >= sectionRanges[i].startTick && at < sectionRanges[i].endTick)
                    { ahead = static_cast<int> (i); break; }

            const bool fills = ahead >= 0 && ahead < static_cast<int> (sectionGuitar2Fills.size())
                               && sectionGuitar2Fills[static_cast<size_t> (ahead)] != 0;
            const int value = fills ? g2LevelFill.load() : g2LevelFull.load();

            sendGuitar2Level (midi, value, barTicks > 0 ? static_cast<int> (at / barTicks) + 1 : 0, fills);
        }
    }

    // Still emit past the bar line, so the last chord is allowed to release.
    // Only the PLAYHEAD stops at the end; the sound finishes properly.
    if (songStart >= sequenceEndTick)
    {
        // THE SONG IS OVER AND THE LAST CHORD HAS BEEN RELEASED. Park at the
        // top, paused, so playing it again is one button.
        //
        // It used to stop where it ended and stay there, and the only way back
        // to the beginning was to stop and start the host transport - because
        // on its own clock Ghostband ignores the host's position, so dragging
        // the host's playhead does nothing. Two actions in the host to undo
        // something that happened in the plugin, and it had to be explained on
        // the status line every time.
        //
        // HERE rather than at the last bar line, which is where the playhead
        // stops: rewinding at the bar line would cut the final chord off
        // mid-ring. This is the point where there is genuinely nothing left to
        // send.
        //
        // Pausing rather than looping is the point of the request - "so i then
        // have to only press play again for it to start the song once more". A
        // band that starts over on its own would be a different feature.
        if (! paused.load())
        {
            sendAllNotesOff (midi, 0);

            paused.store (true);
            rewindPending.store (true);   // consumed at the top of the next block
            songFinished.store (true);    // so the interface can say why it stopped
            playbackTick.store (0);
            activeSection.store (-1);

            wasPlaying = false;
            transportRunning.store (false);
        }
        return;   // nothing left to send, and it does not loop on its own
    }

    emitSpan (songStart, songEnd, 0.0);
}

//==============================================================================

GhostbandProcessor::Status GhostbandProcessor::getStatus() const
{
    const juce::ScopedLock sl (stateLock);
    return status;
}

std::vector<gb::SectionReport> GhostbandProcessor::getSections() const
{
    const juce::ScopedLock sl (stateLock);
    return sections;
}

juce::File GhostbandProcessor::getPlanFile() const
{
    const juce::ScopedLock sl (stateLock);
    return planFile;
}

int GhostbandProcessor::getSequenceNoteOnCount (int channel, int minNote) const
{
    const juce::SpinLock::ScopedLockType lock (sequenceLock);
    int n = 0;
    for (const TimedMessage& m : sequence)
        if (m.message.isNoteOn() && m.message.getChannel() == channel
            && m.message.getNoteNumber() >= minNote)
            ++n;
    return n;
}

juce::String GhostbandProcessor::getSequenceControllers (int channel) const
{
    const juce::SpinLock::ScopedLockType lock (sequenceLock);
    juce::String out;
    for (const TimedMessage& m : sequence)
        if (m.message.isController() && m.message.getChannel() == channel)
            out << m.message.getControllerNumber() << "="
                << m.message.getControllerValue() << " ";
    return out.trim();
}

juce::Range<int> GhostbandProcessor::getPlayedNoteRange (int part) const
{
    const gb::PhraseProfile* prof = nullptr;
    int channel = 0;

    {
        const juce::ScopedLock sl (stateLock);
        switch (part)
        {
            case 2: if (haveGuitar)  { prof = &guitarProfile;  channel = guitarProfile.channel;  } break;
            case 3: if (havePiano)   { prof = &pianoProfile;   channel = pianoProfile.channel;   } break;
            case 4: if (haveGuitar2) { prof = &guitar2Profile; channel = guitar2Profile.channel; } break;
            default: break;
        }
    }

    if (prof == nullptr || channel < 1)
        return {};

    int lowest = 128, highest = -1;
    {
        const juce::SpinLock::ScopedLockType lock (sequenceLock);
        for (const TimedMessage& m : sequence)
        {
            if (! m.message.isNoteOn() || m.message.getChannel() != channel)
                continue;

            const int note = m.message.getNoteNumber();
            if (prof->isSwitchNote (note))
                continue;

            lowest  = juce::jmin (lowest, note);
            highest = juce::jmax (highest, note);
        }
    }

    return lowest > highest ? juce::Range<int>() : juce::Range<int> (lowest, highest);
}

int GhostbandProcessor::getSequenceLowestNote (int channel) const
{
    const juce::SpinLock::ScopedLockType lock (sequenceLock);
    int lowest = 128;
    for (const TimedMessage& m : sequence)
        if (m.message.isNoteOn() && m.message.getChannel() == channel)
            lowest = juce::jmin (lowest, m.message.getNoteNumber());
    return lowest;
}

int GhostbandProcessor::getSequenceHighestNote (int channel) const
{
    const juce::SpinLock::ScopedLockType lock (sequenceLock);
    int highest = -1;
    for (const TimedMessage& m : sequence)
        if (m.message.isNoteOn() && m.message.getChannel() == channel)
            highest = juce::jmax (highest, m.message.getNoteNumber());
    return highest;
}

int GhostbandProcessor::getSequencePitchSum (int channel) const
{
    const juce::SpinLock::ScopedLockType lock (sequenceLock);
    int sum = 0;
    for (const TimedMessage& m : sequence)
        if (m.message.isNoteOn() && m.message.getChannel() == channel)
            sum += m.message.getNoteNumber();
    return sum;
}

int GhostbandProcessor::getBeatTicks() const
{
    // NO LOCKS AT ALL NOW, and that is the third version of this function.
    //
    // The first held stateLock and then took sequenceLock, while processBlock
    // took sequenceLock and then stateLock - a lock-order inversion, and a
    // deadlock the moment they interleaved. It froze Gig Performer solid: the
    // audio thread blocked on stateLock while holding sequenceLock, and the
    // message thread SPUN on sequenceLock while holding stateLock. A spinning
    // message thread is an unresponsive host, so it did not even present as an
    // audio glitch - the whole application stopped answering. See THE LOCK
    // ORDER RULE in NEXT.md.
    //
    // The second took the two locks separately, never nested. That fixed the
    // deadlock and left a smaller fault: a regenerate landing between the two
    // acquisitions returns a time signature from one song and a bar length from
    // another.
    //
    // This one reads the answer, which is published as a single value at the
    // moment both halves of it are known. Nothing to interleave, and two fewer
    // lock acquisitions on a path the tracker hits thirty times a second.
    return juce::jmax (1, beatTicksForUi.load());
}

std::vector<GhostbandProcessor::TrackerCell>
GhostbandProcessor::getTrackerCells (int firstTick, int rows,
                                     const std::vector<int>& channels,
                                     int ticksPerRow) const
{
    const int perRow = ticksPerRow > 0 ? ticksPerRow : getBeatTicks();
    const int n = static_cast<int> (channels.size());

    std::vector<TrackerCell> out (static_cast<size_t> (juce::jmax (0, rows) * n));
    if (rows <= 0 || n == 0)
        return out;

    const int lastTick = firstTick + rows * perRow;

    // WHICH COLUMN CAN CARRY A KEYSWITCH, and which profile says so. Worked out
    // once per call rather than per event: the loop below runs over every
    // message in view, thirty times a second, against an audio thread that does
    // not wait for this lock.
    std::vector<const gb::PhraseProfile*> profFor (static_cast<size_t> (n), nullptr);

    for (int c = 0; c < n; ++c)
    {
        const int ch = channels[static_cast<size_t> (c)];

        if (haveGuitar  && ch == guitarProfile.channel)  profFor[(size_t) c] = &guitarProfile;
        if (havePiano   && ch == pianoProfile.channel)   profFor[(size_t) c] = &pianoProfile;
        if (haveGuitar2 && ch == guitar2Profile.channel) profFor[(size_t) c] = &guitar2Profile;
    }

    const juce::SpinLock::ScopedLockType lock (sequenceLock);

    // BINARY SEARCH, not a full walk. This is called thirty times a second by
    // the tracker's timer while the audio thread is trying to take the same
    // lock - and the audio thread uses a TRY-lock, so it does not wait, it
    // simply skips the block and sends nothing. Walking forty thousand events
    // to find the hundred in view was a MIDI dropout every time the window
    // moved.
    //
    // The sequence is sorted by tick, so the window can be found rather than
    // searched for. Typically a hundred events instead of forty thousand.
    const auto begin = std::lower_bound (sequence.begin(), sequence.end(), firstTick,
                                         [] (const TimedMessage& m, int t)
                                         { return m.tick < t; });

    for (auto it = begin; it != sequence.end() && it->tick < lastTick; ++it)
    {
        const TimedMessage& m = *it;
        const int row = (m.tick - firstTick) / perRow;
        if (row < 0 || row >= rows)
            continue;

        int col = -1;
        for (int c = 0; c < n; ++c)
            if (channels[static_cast<size_t> (c)] == m.message.getChannel()) { col = c; break; }
        if (col < 0)
            continue;

        TrackerCell& cell = out[static_cast<size_t> (row * n + col)];

        if (m.message.isNoteOn())
        {
            const int note = m.message.getNoteNumber();
            const gb::PhraseProfile* prof = profFor[static_cast<size_t> (col)];

            const auto kind = prof != nullptr ? prof->switchKind (note)
                                              : gb::PhraseProfile::SwitchKind::None;

            if (kind != gb::PhraseProfile::SwitchKind::None)
            {
                // NOT MUSIC, and no longer counted as it. A switch goes out at
                // a fixed velocity, so it used to beat any quieter note in the
                // same cell for the one line a row has - showing an instruction
                // where something was played, and showing it as a note two
                // octaves above anything the instrument owns.
                //
                // It is not a hit either: `x3` on a row is how many times that
                // part was struck, and wiring is not a strike.
                ++cell.switchCount;

                if (cell.switchKind == gb::PhraseProfile::SwitchKind::None)
                {
                    cell.switchKind  = kind;
                    cell.switchValue = m.message.getVelocity();
                }

                continue;
            }

            ++cell.hits;

            // The LOUDEST note on the beat wins the cell. A beat can carry a
            // chord or a flam, and a tracker row has one line - showing the
            // hardest-hit note is the one choice that never hides the thing you
            // were listening for.
            if (m.message.getVelocity() > cell.velocity)
            {
                cell.note     = note;
                cell.velocity = m.message.getVelocity();
            }
        }
        else if (m.message.isController() && cell.cc < 0)
        {
            cell.cc      = m.message.getControllerNumber();
            cell.ccValue = m.message.getControllerValue();
        }
    }

    return out;
}

int GhostbandProcessor::getBarTicks() const
{
    const juce::SpinLock::ScopedLockType lock (sequenceLock);
    return barTicks;
}

void GhostbandProcessor::getStateInformation (juce::MemoryBlock& destData)
{
    juce::XmlElement xml ("GhostbandState");
    xml.setAttribute ("plan",       getPlanFile().getFullPathName());
    xml.setAttribute ("complexity", complexity.load());
    xml.setAttribute ("humanize",   humanize.load());
    xml.setAttribute ("fills",      fills.load());
    xml.setAttribute ("intuition",  intuition.load());
    xml.setAttribute ("theme",      theme.load());
    xml.setAttribute ("seed",       seed.load());
    xml.setAttribute ("editorW",    editorWidth.load());
    xml.setAttribute ("editorH",    editorHeight.load());
    xml.setAttribute ("planTempo",  usePlanTempo.load());
    xml.setAttribute ("trackerZoom", trackerZoom.load());

    // The mix and the channel assignments are part of how a rig is set up, not
    // scratch values. Leaving them out meant every knob sprang back to full and
    // every channel back to its default the moment the host was restarted.
    xml.setAttribute ("levelDrums",  levelDrums.load());
    xml.setAttribute ("levelBass",   levelBass.load());
    xml.setAttribute ("levelGuitar",  levelGuitar.load());
    xml.setAttribute ("levelGuitar2", levelGuitar2.load());
    xml.setAttribute ("levelGuitar2Fills", levelGuitar2Fills.load());
    for (int i = 0; i < 5; ++i)
        xml.setAttribute ("busy" + juce::String (i), busyTrim[i].load());
    xml.setAttribute ("shredTrim", shredTrim.load());
    xml.setAttribute ("soloClimb", soloClimb.load());
    xml.setAttribute ("soloTheme", soloTheme.load());
    xml.setAttribute ("soloTricks", soloTricks.load());
    for (size_t i = 0; i < articMarks.size(); ++i)
        if (articMarks[i].load() != 0)
            xml.setAttribute ("artMark" + juce::String (static_cast<int> (i)), articMarks[i].load());
    xml.setAttribute ("levelPiano",   levelPiano.load());
    xml.setAttribute ("levelGuitarQuiet", levelGuitarQuiet.load());

    xml.setAttribute ("chDrums",  channelDrums.load());
    xml.setAttribute ("chBass",   channelBass.load());
    xml.setAttribute ("chGuitar",  channelGuitar.load());
    xml.setAttribute ("chGuitar2", channelGuitar2.load());
    xml.setAttribute ("chPiano",   channelPiano.load());
    copyXmlToBinary (xml, destData);
}

void GhostbandProcessor::setStateInformation (const void* data, int sizeInBytes)
{
    std::unique_ptr<juce::XmlElement> xml (getXmlFromBinary (data, sizeInBytes));
    if (xml == nullptr || ! xml->hasTagName ("GhostbandState"))
        return;

    complexity.store (juce::jlimit (0.0, 1.0, xml->getDoubleAttribute ("complexity", 0.5)));
    humanize.store   (juce::jlimit (0.0, 1.0, xml->getDoubleAttribute ("humanize", 0.5)));
    fills.store      (juce::jlimit (0.0, 1.0,
                          xml->getDoubleAttribute ("fills", 0.62)));
    intuition.store  (juce::jlimit (0.0, 1.0,
                          xml->getDoubleAttribute ("intuition", 0.5)));

    // applyTheme ignores an index it does not have, so a session saved by a
    // later build naming a theme this one lacks keeps the default rather than
    // landing on whichever happens to sit at that number.
    theme.store (xml->getIntAttribute ("theme", 0));
    ghost::applyTheme (theme.load());
    seed.store       (xml->getIntAttribute ("seed", 1));
    // The floor moved with the type: 560x690 was a size at which 11pt body text
    // just fitted, and nothing readable fits in it. The default matches the
    // header, so a session saved before this opens at the new size rather than
    // at a cramped old one.
    editorWidth.store  (juce::jlimit (700, 2400, xml->getIntAttribute ("editorW", 800)));
    editorHeight.store (juce::jlimit (850, 2200, xml->getIntAttribute ("editorH", 960)));
    usePlanTempo.store (xml->getBoolAttribute ("planTempo", true));
    trackerZoom.store (juce::jlimit (0, numTrackerZooms - 1,
                                     xml->getIntAttribute ("trackerZoom", 0)));

    const auto level = [&xml] (const char* key)
    {
        return static_cast<float> (juce::jlimit (0.0, 1.0,
                                       xml->getDoubleAttribute (key, 1.0)));
    };
    levelDrums.store  (level ("levelDrums"));
    levelBass.store   (level ("levelBass"));
    levelGuitar.store  (level ("levelGuitar"));
    // A song saved before the ACOU knob had one GTR level for both guitars:
    // the acoustic starts where that was, so nothing it had sounds different.
    levelGuitarQuiet.store (xml->hasAttribute ("levelGuitarQuiet") ? level ("levelGuitarQuiet")
                                                                     : levelGuitar.load());
    levelGuitar2.store (level ("levelGuitar2"));
    levelGuitar2Fills.store (static_cast<float> (juce::jlimit (0.0, 1.0,
                                 xml->getDoubleAttribute ("levelGuitar2Fills", kFillsLevelDefault))));
    for (int i = 0; i < 5; ++i)
        busyTrim[i].store (static_cast<float> (juce::jlimit (-1.0, 1.0,
                               xml->getDoubleAttribute ("busy" + juce::String (i), 0.0))));
    shredTrim.store (static_cast<float> (juce::jlimit (-1.0, 1.0, xml->getDoubleAttribute ("shredTrim", 0.0))));
    soloClimb.store  (static_cast<float> (juce::jlimit (-1.0, 1.0, xml->getDoubleAttribute ("soloClimb", 0.0))));
    soloTheme.store  (static_cast<float> (juce::jlimit (-1.0, 1.0, xml->getDoubleAttribute ("soloTheme", 0.0))));
    soloTricks.store (static_cast<float> (juce::jlimit (-1.0, 1.0, xml->getDoubleAttribute ("soloTricks", 0.0))));
    for (size_t i = 0; i < articMarks.size(); ++i)
        articMarks[i].store (juce::jlimit (0, 2, xml->getIntAttribute ("artMark" + juce::String (static_cast<int> (i)), 0)));
    levelPiano.store  (level ("levelPiano"));

    channelDrums.store  (juce::jlimit (1, 16, xml->getIntAttribute ("chDrums", 10)));
    channelBass.store   (juce::jlimit (1, 16, xml->getIntAttribute ("chBass", 1)));
    channelGuitar.store  (juce::jlimit (1, 16, xml->getIntAttribute ("chGuitar", 2)));
    channelGuitar2.store (juce::jlimit (1, 16, xml->getIntAttribute ("chGuitar2", 11)));
    channelPiano.store  (juce::jlimit (1, 16, xml->getIntAttribute ("chPiano", 3)));

    // The song a saved gig names. A gig file is data from wherever it came from:
    // a network path here would be followed the moment the gig opens (S-2).
    const juce::String planPathInState = xml->getStringAttribute ("plan");
    const juce::File file (gb::isNetworkPath (planPathInState.toStdString()) ? juce::String() : planPathInState);
    if (file != juce::File() && file.existsAsFile())
        loadPlan (file);

    // THE GIG WINS (audit B-3, 2026-11-28; the owner: "the gig should win").
    // loadPlan takes the song file's own seed and dials, which threw away the
    // ones the gig had saved: roll the dice, turn the dials, save the gig, and
    // the next day the band played the file's. With no file (the built-in song)
    // nothing was regenerated at all, so the knobs showed one thing and the
    // audio played another. What the gig saved is put back, only for what the gig
    // actually holds (an older gig without a value lets the file's stand), and the
    // song is regenerated so what is heard is what the knobs say.
    {
        bool changed = false;
        const auto has = [&xml] (const char* k) { return xml->hasAttribute (k); };
        if (has ("complexity")) { complexity.store (juce::jlimit (0.0, 1.0, xml->getDoubleAttribute ("complexity", 0.5))); changed = true; }
        if (has ("humanize"))   { humanize.store   (juce::jlimit (0.0, 1.0, xml->getDoubleAttribute ("humanize", 0.5)));   changed = true; }
        if (has ("fills"))      { fills.store      (juce::jlimit (0.0, 1.0, xml->getDoubleAttribute ("fills", 0.62)));      changed = true; }
        if (has ("intuition"))  { intuition.store  (juce::jlimit (0.0, 1.0, xml->getDoubleAttribute ("intuition", 0.5)));  changed = true; }
        if (has ("seed"))       { seed.store       (std::max (1, xml->getIntAttribute ("seed", 1)));                        changed = true; }
        if (changed)
            regenerate();
        else
            stateChanged.sendChangeMessage();
    }
}

juce::AudioProcessorEditor* GhostbandProcessor::createEditor()
{
    return new GhostbandEditor (*this);
}

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new GhostbandProcessor();
}


//==============================================================================
// THE GUITAR 2 ARTICULATION TEST. The owner: "every articulation used and in
// the hands and control of ghostband". The ones marked unavailable are in the
// Shreddage 3.5 Hydra manual (pp. 33-35) and not yet sent by Ghostband; they
// are listed so the gap is visible, greyed rather than hidden.
const std::vector<GhostbandProcessor::ArticDemo>& GhostbandProcessor::guitar2ArticDemos()
{
    static const std::vector<ArticDemo> demos = {
        { "sustain (picked notes)",           "CC40 = 10",       true  },
        { "rake into a note",                 "CC40 = 31",       true  },
        { "pinch harmonic",                   "CC40 = 52",       true  },
        { "natural harmonics",                "CC40 = 73",       true  },
        { "tapping",                          "CC40 = 94",       true  },
        { "choke",                            "CC40 = 116",      true  },
        { "hammer-ons and pull-offs",         "legato",          true  },
        { "bend up into a note",              "pitch wheel",     true  },
        { "bend up and release",              "pitch wheel",     true  },
        { "pre-bend and release",             "pitch wheel",     true  },
        { "slide into a note",                "pitch wheel",     true  },
        { "vibrato",                          "CC 1",            true  },
        { "wide vibrato",                     "CC 1",            true  },
        { "legato slide",                     "C0 held, overlap", true  },
        { "palm-muted lead",                  "key 13",          true  },
        { "staccato",                         "key 14",          true  },
        { "tremolo picking",                  "key 18",          true  },
        { "slide to the next note",           "FX key 24",       true  },
        { "fret noise",                       "FX key 25",       true  },
        { "slide in from / out to the neck",  "FX key 26",       true  },
        { "thrash note",                      "FX key 27",       true  },
        { "picking mode (down, then alternate)", "keys 109, 110", true  },
        { "capo",                             "learned control", false },
    };
    return demos;
}

int GhostbandProcessor::guitar2ArticMark (int index) const
{
    return (index >= 0 && index < static_cast<int> (articMarks.size())) ? articMarks[static_cast<size_t> (index)].load() : 0;
}

void GhostbandProcessor::setGuitar2ArticMark (int index, int mark)
{
    if (index >= 0 && index < static_cast<int> (articMarks.size()))
        articMarks[static_cast<size_t> (index)].store (juce::jlimit (0, 2, mark));
}

// One demo as lead notes. Ticks at 480 a quarter, played at 100 bpm; the
// phrase switch sits a beat ahead so the section's articulation is set first.
static gb::PhrasePart articDemoPart (int index)
{
    using BS = gb::LeadIntent::BendShape;
    gb::PhrasePart part;
    gb::PhraseIntent pi;
    pi.tick = 240; pi.feel = gb::PhraseFeel::Solo; pi.accent = 0.9;
    part.phrases.push_back (pi);

    int t = 720;
    auto note = [&part, &t] (int len, int pitch, double accent = 0.9) -> gb::LeadIntent&
    {
        gb::LeadIntent li;
        li.tick = t; li.durationTicks = len; li.pitch = pitch; li.accent = accent;
        part.lead.push_back (li);
        t += len;
        return part.lead.back();
    };

    switch (index)
    {
        // Long enough to hear it ring and fade (the owner: "hitting it and
        // letting it ring out until it fades away naturally").
        case 0:  note (480, 64); note (3840, 69); break;
        case 1:  note (960, 69).artic = gb::LeadArtic::Rake; break;
        case 2:  note (240, 64); { auto& n = note (1200, 69); n.artic = gb::LeadArtic::Pinch; n.vibrato = true; } break;
        case 3:  note (720, 76).artic = gb::LeadArtic::Harmonic; note (720, 71).artic = gb::LeadArtic::Harmonic;
                 note (960, 64).artic = gb::LeadArtic::Harmonic; break;
        case 4:  for (int p : { 76, 64, 69, 76, 64, 69, 76, 64, 69 })
                 { auto& n = note (80, p); n.artic = gb::LeadArtic::Tap; n.slur = true; }
                 note (480, 76).artic = gb::LeadArtic::Tap; break;
        case 5:  for (int k = 0; k < 3; ++k) { note (120, 64).artic = gb::LeadArtic::Choke; t += 120; }
                 note (720, 67); break;
        case 6:  for (int p : { 64, 66, 67, 66, 64, 66, 67, 69 }) note (120, p); note (720, 67); break;
        case 7:  { auto& n = note (960, 69); n.bendSemis = 2; n.bendShape = BS::Into; n.vibrato = true; } break;
        case 8:  { auto& n = note (1440, 69); n.bendSemis = 2; n.bendShape = BS::Release; n.vibrato = true; }
                 note (480, 64); break;
        case 9:  { auto& n = note (1440, 69); n.bendSemis = 2; n.bendShape = BS::PreBend; n.wideVibrato = true; } break;
        case 10: note (480, 64); { auto& n = note (960, 69); n.bendSemis = 1; n.bendShape = BS::Scoop; n.vibrato = true; } break;
        case 11: note (2880, 69).vibrato = true; break;
        case 12: note (2880, 69).wideVibrato = true; break;
        // Row 13: a slide up a fourth and back down a third, no re-pick.
        case 13: note (720, 64).glide = true; note (720, 69).glide = true; note (1440, 66); break;
        // Rows 14-16. Each ends on a plain ringing note, so you hear the
        // articulation let go as well as take hold.
        case 14: for (int k = 0; k < 4; ++k)          // the gallop, muted
                 {
                     note (240, 64).artic = gb::LeadArtic::Mute;
                     note (120, 64).artic = gb::LeadArtic::Mute;
                     note (120, 64).artic = gb::LeadArtic::Mute;
                 }
                 note (1440, 69); break;
        case 15: for (int p : { 69, 67, 69, 72 })     // clipped, air between
                 { note (100, p).artic = gb::LeadArtic::Staccato; t += 140; }
                 note (1440, 69); break;
        // Rows 17-21, the FX keys and the pick direction.
        case 17: note (960, 64).glide = true; note (1440, 67); break;
        case 18: note (960, 64); t += 480; note (1440, 67).fretNoise = true; break;
        case 19: { auto& n = note (1920, 69); n.neckSlideIn = true; n.slideOff = true; } break;
        case 20: note (1920, 64).thrashRepeats = 5; note (1440, 67); break;
        case 21: for (int k = 0; k < 8; ++k) note (120, 64).pick = gb::LeadIntent::Pick::Down;
                 t += 240;
                 for (int k = 0; k < 8; ++k) note (120, 64).pick = gb::LeadIntent::Pick::Alternate;
                 note (1440, 64); break;
        case 16: note (1440, 69).artic = gb::LeadArtic::Tremolo;
                 note (960, 72).artic = gb::LeadArtic::Tremolo;
                 note (1440, 69); break;
        default: break;
    }
    return part;
}

std::vector<double> GhostbandProcessor::auditionGuitar2Artic (int index)
{
    gb::PhraseProfile profile;
    {
        const juce::ScopedLock sl (stateLock);
        if (! haveGuitar2)
            return {};
        profile = guitar2Profile;
    }

    const auto& demos = guitar2ArticDemos();
    const double sr = juce::jmax (8000.0, getSampleRate());
    const double secondsPerTick = 60.0 / (100.0 * gb::kPPQ);
    const double gapSeconds = 0.6;

    std::vector<double> starts;
    std::vector<PendingMessage> queued;
    double at = 0.0;

    for (int i = 0; i < static_cast<int> (demos.size()); ++i)
    {
        if (index >= 0 && i != index) continue;
        if (! demos[static_cast<size_t> (i)].available) { if (index >= 0) return {}; continue; }

        const gb::PhrasePart part = articDemoPart (i);
        gb::MidiTrack track;
        profile.render (part, track);

        std::vector<gb::MidiEvent> ev = track.events;
        std::stable_sort (ev.begin(), ev.end(), [] (const gb::MidiEvent& a, const gb::MidiEvent& b)
                          { return a.tick != b.tick ? a.tick < b.tick : a.order < b.order; });

        int lastTick = 0;
        for (const gb::MidiEvent& e : ev)
        {
            if (e.bytes.empty() || e.bytes[0] == 0xFF) continue;
            const double when = at + e.tick * secondsPerTick;
            queued.push_back ({ static_cast<int> (when * sr),
                                juce::MidiMessage (e.bytes.data(), static_cast<int> (e.bytes.size())) });
            lastTick = std::max (lastTick, e.tick);
        }
        // The demo "starts" when its first note does, a beat and a half in.
        starts.push_back (at + 720 * secondsPerTick);
        at += lastTick * secondsPerTick + gapSeconds;
    }

    const juce::SpinLock::ScopedLockType lock (auditionLock);
    restateLevelsLocked();
    for (PendingMessage& m : queued)
        pendingAuditions.push_back (std::move (m));
    return starts;
}

int GhostbandProcessor::notesOnChannelForTesting (int channel) const
{
    const juce::SpinLock::ScopedLockType lock (sequenceLock);
    int n = 0;
    for (const TimedMessage& tm : sequence)
        if (tm.message.isNoteOn() && tm.message.getChannel() == channel
            && tm.message.getNoteNumber() >= 30 && tm.message.getNoteNumber() <= 100)
            ++n;
    return n;
}
