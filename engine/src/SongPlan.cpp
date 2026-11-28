#include "ghostband/SongPlan.h"
#include <algorithm>
#include "ghostband/Json.h"
#include "ghostband/Music.h"

#include <cctype>
#include <cstdio>

namespace gb {

static std::string toLower (std::string s)
{
    for (char& c : s)
        c = static_cast<char> (std::tolower (static_cast<unsigned char> (c)));
    return s;
}

std::string inferRole (const std::string& sectionName)
{
    std::string s = toLower (sectionName);

    // Drop trailing digits and separators: "verse_2" and "verse2" both -> "verse".
    while (! s.empty() && (std::isdigit (static_cast<unsigned char> (s.back()))
                           || s.back() == '_' || s.back() == '-' || s.back() == ' '))
        s.pop_back();

    if (s == "intro"      || s == "count_in")  return "intro";
    if (s == "verse"      || s == "vs")        return "verse";
    if (s == "chorus"     || s == "hook")      return "chorus";
    if (s == "prechorus"  || s == "pre")       return "verse";
    if (s == "bridge"     || s == "middle")    return "bridge";
    if (s == "solo"       || s == "lead")      return "solo";
    if (s == "breakdown"  || s == "break")     return "breakdown";
    if (s == "outro"      || s == "ending")    return "ending";
    return s.empty() ? "verse" : s;
}

// "full", "none", or a list like "drums+bass" or "drums, guitar". Anything not
// named is silent, which is how a section drops the band down to one part.
static void parsePlays (const std::string& spec, SectionPlan& s)
{
    const std::string p = toLower (spec);

    const bool all  = (p.empty() || p == "full" || p == "all" || p == "band");
    const bool none = (p == "none" || p == "silent");

    s.playsDrums = s.playsBass = s.playsGuitar = s.playsGuitar2 = s.playsPiano = all;
    if (all || none)
        return;

    std::string token;
    auto commit = [&s, &token]
    {
        if (token.empty()) return;
        if      (token == "drums"  || token == "drum")   s.playsDrums  = true;
        else if (token == "bass")                        s.playsBass   = true;
        else if (token == "guitar" || token == "gtr")    s.playsGuitar  = true;
        else if (token == "guitar2" || token == "gtr2"
              || token == "lead_guitar")                 s.playsGuitar2 = true;
        else if (token == "piano"  || token == "keys")   s.playsPiano   = true;
        token.clear();
    };

    for (char c : p)
    {
        if (c == '+' || c == ',' || c == ' ' || c == '&') commit();
        else token += c;
    }
    commit();
}

static void loadSection (const Json& j, SectionPlan& s, int index)
{
    s.name = j.stringOr ("name", "section" + std::to_string (index + 1));
    s.role = j.stringOr ("role", inferRole (s.name));

    s.bars      = j.intOr    ("bars", 8);
    s.intensity = j.numberOr ("intensity", 0.5);
    s.feel      = toLower (j.stringOr ("feel", "straight"));

    s.chords      = j.stringArray ("chords");
    s.bassPattern = toLower (j.stringOr ("bass", j.stringOr ("bass_pattern", "auto")));
    s.fill        = toLower (j.stringOr ("fill", "auto"));
    s.plays       = toLower (j.stringOr ("plays", "full"));
    parsePlays (s.plays, s);

    s.guitarPhrase  = toLower (j.stringOr ("guitar",  "auto"));
    s.guitar2Phrase = toLower (j.stringOr ("guitar2", "auto"));
    s.pianoPhrase  = toLower (j.stringOr ("piano",  "auto"));
    s.lead         = toLower (j.stringOr ("lead",   "auto"));
    s.guitarInstrument = toLower (j.stringOr ("guitar_instrument", "auto"));
    // A section's own reroll count (ctrl-click). It shapes the section's seed, so
    // leaving it out of the file meant Save, Takes and undo all brought a
    // rerolled section back as it was before (audit B-2, 2026-11-28).
    s.reroll = static_cast<unsigned> (std::clamp (j.intOr ("reroll", 0), 0, 1000000));

    s.vary        = j.boolOr  ("vary", true);

    if (s.intensity < 0.0) s.intensity = 0.0;
    if (s.intensity > 1.0) s.intensity = 1.0;
    if (s.bars < 1)        s.bars = 1;

    // A ceiling as well as a floor. 2,000,000 bars overflowed the tick count -
    // the song reported a NEGATIVE length - and took 36 seconds and 37 million
    // drum hits to render, on the host's interface thread. The longest section
    // in any shipped song is 16 bars; 256 is room for anything musical.
    if (s.bars > kMaxSectionBars) s.bars = kMaxSectionBars;
}

static bool fromJson (const Json& j, const std::string& sourceName,
                      SongPlan& out, std::string& error)
{
    if (! j.isObject())
    {
        error = sourceName + ": top level must be a JSON object";
        return false;
    }

    out = SongPlan();

    // "title" OR "name". The generator that wrote all thirty-four presets emits
    // "name", and this only ever read "title" - so every generated song was
    // called "Untitled" everywhere a song's name is shown. It surfaced in the
    // take library, where two takes of different songs both read "Untitled",
    // which is precisely the thing that list exists to tell apart.
    //
    // Accepting both rather than rewriting thirty-four files, because a plan
    // somebody wrote by hand may legitimately use either.
    out.title = j.stringOr ("title", j.stringOr ("name", "Untitled"));
    out.key   = j.stringOr ("key", "E");
    out.mode  = toLower (j.stringOr ("mode", "natural_minor"));
    out.bpm   = j.numberOr ("bpm", 120.0);

    if (j.has ("time_signature") && j["time_signature"].isArray() && j["time_signature"].size() >= 2)
    {
        out.timeSigNumerator   = j["time_signature"][0].asInt (4);
        out.timeSigDenominator = j["time_signature"][1].asInt (4);
    }

    out.style      = toLower (j.stringOr ("style", "hard_rock"));
    out.bassTuning = toLower (j.stringOr ("bass_tuning", "standard"));
    out.playStyle  = toLower (j.stringOr ("play_style", "pick"));

    out.transpose  = j.intOr ("transpose", 0);
    out.complexity = j.numberOr ("complexity", 0.5);
    out.humanize   = j.numberOr ("humanize", 0.5);
    out.fills      = j.numberOr ("fills", 0.62);
    out.intuition  = j.numberOr ("intuition", 0.5);
    out.seed       = static_cast<unsigned> (j.intOr ("seed", 1));
    out.ending     = toLower (j.stringOr ("ending", "hard_stop"));

    // Blues and shuffle styles swing by default, because a straight twelve bar
    // is not a twelve bar. A plan can still say otherwise.
    const double defaultSwing = (out.style == "blues" || out.style == "shuffle") ? 0.62 : 0.0;
    out.swing      = std::max (0.0, std::min (1.0, j.numberOr ("swing", defaultSwing)));

    out.drumProfile   = j.stringOr ("drum_profile", out.drumProfile);
    out.bassProfile   = j.stringOr ("bass_profile", out.bassProfile);
    out.guitarProfile  = j.stringOr ("guitar_profile", "");
    out.guitar2Profile = j.stringOr ("guitar2_profile", "");
    out.guitarQuietProfile = j.stringOr ("guitar_quiet_profile", "");
    out.guitarPatternProfile = j.stringOr ("guitar_pattern_profile", "");
    out.pianoProfile  = j.stringOr ("piano_profile", "");

    {
        const Json& sound = j["sound"];
        if (sound.isObject())
            for (const std::string& part : sound.keys())
            {
                const Json& pins = sound[part];
                if (! pins.isObject())
                    continue;
                for (const std::string& control : pins.keys())
                    out.sound[toLower (part)][control]
                        = std::max (0.0, std::min (1.0, pins[control].asNumber (0.0)));
            }
    }

    if (out.bpm < 20.0)  out.bpm = 20.0;
    if (out.bpm > 300.0) out.bpm = 300.0;
    if (out.complexity < 0.0) out.complexity = 0.0;
    if (out.complexity > 1.0) out.complexity = 1.0;
    if (out.humanize   < 0.0) out.humanize   = 0.0;
    if (out.humanize   > 1.0) out.humanize   = 1.0;
    if (out.fills      < 0.0) out.fills      = 0.0;
    if (out.fills      > 1.0) out.fills      = 1.0;
    if (out.intuition  < 0.0) out.intuition  = 0.0;
    if (out.intuition  > 1.0) out.intuition  = 1.0;
    if (out.timeSigNumerator   < 1) out.timeSigNumerator   = 4;
    if (out.timeSigDenominator < 1) out.timeSigDenominator = 4;

    // A beat is a whole number of ticks only for a power-of-two denominator,
    // and "1000/3" was accepted: 4 bars ran 22 minutes. Up to 32 beats a bar,
    // a denominator of 1 to 32 that is a power of two; anything else is 4.
    if (out.timeSigNumerator > 32) out.timeSigNumerator = 4;
    {
        const int d = out.timeSigDenominator;
        if (d > 32 || (d & (d - 1)) != 0) out.timeSigDenominator = 4;
    }
    if (out.transpose < -24 || out.transpose > 24) out.transpose = 0;

    const Json& secs = j["sections"];
    if (! secs.isArray() || secs.size() == 0)
    {
        error = sourceName + ": \"sections\" must be a non-empty array";
        return false;
    }

    // And a ceiling on how many: with 256 bars each this keeps a whole song
    // under 128 x 256 bars, far inside what the tick count can hold.
    // A section that would take the song past kMaxTotalBars ends the song there:
    // dropped whole, never cut short, so its chords never outrun its bars.
    int totalBars = 0;
    for (size_t i = 0; i < secs.size() && i < static_cast<size_t> (kMaxSections); ++i)
    {
        SectionPlan s;
        loadSection (secs[i], s, static_cast<int> (i));
        if (totalBars + s.bars > kMaxTotalBars && ! out.sections.empty())
            break;
        totalBars += s.bars;
        out.sections.push_back (s);
    }

    return true;
}

bool SongPlan::load (const std::string& path, SongPlan& out, std::string& error)
{
    Json j;
    if (! Json::parseFile (path, j, error))
        return false;

    return fromJson (j, path, out, error);
}

bool SongPlan::parse (const std::string& text, const std::string& sourceName,
                      SongPlan& out, std::string& error)
{
    std::string parseError;
    const Json j = Json::parse (text, parseError);

    if (! parseError.empty())
    {
        error = sourceName + ": " + parseError;
        return false;
    }

    return fromJson (j, sourceName, out, error);
}

static std::string jsonEscape (const std::string& s)
{
    std::string out;
    out.reserve (s.size() + 8);
    for (char c : s)
    {
        switch (c)
        {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:   out += c;      break;
        }
    }
    return out;
}

static std::string jsonString (const std::string& s)
{
    return "\"" + jsonEscape (s) + "\"";
}

// Trims a double to something a human would have typed, so a saved plan stays
// readable and diffs cleanly instead of filling up with 0.550000000000000044.
static std::string jsonNumber (double v)
{
    return formatNumber (v);   // exact and locale-free - see Json.h
}

static std::string playsString (const SectionPlan& s)
{
    // Both shortcuts have to count the second guitar, and neither did.
    //
    // "full" was true of a section playing drums, bass, guitar and piano even
    // when the second guitar was switched off - so saving turned it back on,
    // because "full" means everything on the way back in. And "none" was true
    // of a section where ONLY the second guitar played, which saved a lead
    // break as silence and lost it on the next load.
    //
    // A part added after a shortcut was written is exactly what a shortcut
    // fails to notice.
    if (s.playsDrums && s.playsBass && s.playsGuitar && s.playsGuitar2 && s.playsPiano)
        return "full";

    if (! (s.playsDrums || s.playsBass || s.playsGuitar || s.playsGuitar2 || s.playsPiano))
        return "none";

    std::string out;
    auto add = [&out] (const char* n) { if (! out.empty()) out += "+"; out += n; };
    if (s.playsDrums)  add ("drums");
    if (s.playsBass)   add ("bass");
    if (s.playsGuitar)  add ("guitar");
    if (s.playsGuitar2) add ("guitar2");
    if (s.playsPiano)   add ("piano");
    return out;
}

std::string SongPlan::toJson() const
{
    std::string j;
    j += "{\n";
    j += "  \"title\": " + jsonString (title) + ",\n\n";

    j += "  \"key\":  " + jsonString (key) + ",\n";
    j += "  \"mode\": " + jsonString (mode) + ",\n";
    j += "  \"bpm\":  " + jsonNumber (bpm) + ",\n";
    j += "  \"time_signature\": [" + std::to_string (timeSigNumerator) + ", "
                                   + std::to_string (timeSigDenominator) + "],\n\n";

    j += "  \"style\":       " + jsonString (style) + ",\n";
    j += "  \"bass_tuning\": " + jsonString (bassTuning) + ",\n";
    j += "  \"play_style\":  " + jsonString (playStyle) + ",\n";
    if (transpose != 0)
        j += "  \"transpose\":   " + std::to_string (transpose) + ",\n";
    j += "\n";

    j += "  \"complexity\": " + jsonNumber (complexity) + ",\n";
    j += "  \"humanize\":   " + jsonNumber (humanize) + ",\n";
    j += "  \"fills\":      " + jsonNumber (fills) + ",\n";
    j += "  \"intuition\":  " + jsonNumber (intuition) + ",\n";
    j += "  \"seed\":       " + std::to_string (seed) + ",\n";
    j += "  \"ending\":     " + jsonString (ending) + ",\n\n";

    j += "  \"drum_profile\":   " + jsonString (drumProfile) + ",\n";
    j += "  \"bass_profile\":   " + jsonString (bassProfile);
    if (! guitarProfile.empty()) j += ",\n  \"guitar_profile\": " + jsonString (guitarProfile);
    if (! guitar2Profile.empty()) j += ",\n  \"guitar2_profile\": " + jsonString (guitar2Profile);
    if (! guitarQuietProfile.empty()) j += ",\n  \"guitar_quiet_profile\": " + jsonString (guitarQuietProfile);
    if (! guitarPatternProfile.empty()) j += ",\n  \"guitar_pattern_profile\": " + jsonString (guitarPatternProfile);
    if (! pianoProfile.empty())  j += ",\n  \"piano_profile\":  " + jsonString (pianoProfile);
    j += ",\n\n";

    if (! sound.empty())
    {
        j += "  \"sound\": {";
        bool firstPart = true;
        for (const auto& part : sound)
        {
            j += std::string (firstPart ? "\n" : ",\n") + "    " + jsonString (part.first) + ": { ";
            bool firstPin = true;
            for (const auto& pin : part.second)
            {
                j += std::string (firstPin ? "" : ", ") + jsonString (pin.first) + ": " + jsonNumber (pin.second);
                firstPin = false;
            }
            j += " }";
            firstPart = false;
        }
        j += "\n  },\n\n";
    }

    j += "  \"sections\": [\n";
    for (size_t i = 0; i < sections.size(); ++i)
    {
        const SectionPlan& s = sections[i];
        j += "    {\n";
        j += "      \"name\": " + jsonString (s.name) + ", ";
        j += "\"bars\": " + std::to_string (s.bars) + ", ";
        j += "\"intensity\": " + jsonNumber (s.intensity) + ",\n";
        j += "      \"feel\": " + jsonString (s.feel) + ", ";
        j += "\"plays\": " + jsonString (playsString (s)) + ", ";
        j += "\"fill\": " + jsonString (s.fill);

        if (! s.chords.empty())
        {
            j += ",\n      \"chords\": [";
            for (size_t c = 0; c < s.chords.size(); ++c)
                j += (c ? ", " : "") + jsonString (s.chords[c]);
            j += "]";
        }

        if (s.bassPattern != "auto")   j += ",\n      \"bass\": "   + jsonString (s.bassPattern);
        if (s.guitarPhrase != "auto")  j += ", \"guitar\": "        + jsonString (s.guitarPhrase);
        if (s.guitar2Phrase != "auto") j += ", \"guitar2\": "       + jsonString (s.guitar2Phrase);
        if (s.pianoPhrase != "auto")   j += ", \"piano\": "         + jsonString (s.pianoPhrase);
        if (s.lead != "auto")          j += ", \"lead\": "          + jsonString (s.lead);
        if (s.guitarInstrument != "auto") j += ", \"guitar_instrument\": " + jsonString (s.guitarInstrument);
        if (s.reroll != 0)             j += ", \"reroll\": " + std::to_string (s.reroll);
        if (! s.vary)                  j += ",\n      \"vary\": false";

        j += "\n    }";
        j += (i + 1 < sections.size()) ? ",\n" : "\n";
    }
    j += "  ]\n}\n";

    return j;
}

std::vector<std::string> SongPlan::validate() const
{
    return collectWarnings (true);
}

std::vector<std::string> SongPlan::faults() const
{
    return collectWarnings (false);
}

// `includeAdvice` adds the observations that may be entirely intended. See the
// note on faults() in the header.
std::vector<std::string> SongPlan::collectWarnings (bool includeAdvice) const
{
    std::vector<std::string> warnings;

    bool keyOk = false;
    pitchClassFromName (key, keyOk);
    if (! keyOk)
        warnings.push_back ("key \"" + key + "\" is not a recognised note name; falling back to E");

    static const char* feels[] = { "straight", "half_time", "double_time", "blast" };
    static const char* fills[] = { "auto", "none", "small", "big" };

    for (const SectionPlan& s : sections)
    {
        bool found = false;
        for (const char* f : feels) if (s.feel == f) { found = true; break; }
        if (! found)
            warnings.push_back ("section \"" + s.name + "\": unknown feel \"" + s.feel + "\"; using straight");

        // "plays" is a list, so it is checked by whether parsing found anything
        // rather than against a fixed set of whole strings.
        if (! (s.playsDrums || s.playsBass || s.playsGuitar || s.playsPiano)
            && s.plays != "none" && s.plays != "silent")
        {
            warnings.push_back ("section \"" + s.name + "\": nothing in plays \"" + s.plays
                                + "\" names a part, so the section will be silent");
        }

        found = false;
        for (const char* f : fills) if (s.fill == f) { found = true; break; }
        if (! found)
            warnings.push_back ("section \"" + s.name + "\": unknown fill \"" + s.fill + "\"; using auto");

        for (const std::string& ch : s.chords)
        {
            const Chord parsed = parseChord (ch);

            if (! parsed.valid)
                warnings.push_back ("section \"" + s.name + "\": cannot read chord \"" + ch
                                    + "\", so it falls back to the key");
            else if (! parsed.qualityUnderstood)
                warnings.push_back ("section \"" + s.name + "\": \"" + ch
                                    + "\" - the root is fine but the rest of the name is not one "
                                      "Ghostband knows, so it plays as a plain major triad");
        }

        // A shorter chord list repeating over the bars is normal and intended -
        // "Em C D" over eight bars means keep going round. Only say something
        // when the cycle does not divide evenly, because then the progression
        // lands somewhere different each time through and that is usually a typo.
        if (includeAdvice
            && ! s.chords.empty()
            && static_cast<int> (s.chords.size()) < s.bars
            && s.bars % static_cast<int> (s.chords.size()) != 0)
        {
            warnings.push_back ("section \"" + s.name + "\": " + std::to_string (s.chords.size())
                                + " chords do not divide evenly into " + std::to_string (s.bars)
                                + " bars, so the cycle will land differently each repeat");
        }
    }

    return warnings;
}

} // namespace gb
