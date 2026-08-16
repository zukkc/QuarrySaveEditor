// ============================================================================
//  costume.cpp - CurrentCostumeVariant discovery and in-place rewriting.
//
//  The value is a StrProperty holding pretty-printed JSON:
//
//    { "costumeVariant": { "costume": {
//          "config": "CostumeConfig'/Game/.../AbigailStandard_CostumeData
//                     .AbigailStandard_CostumeData'",
//          "costumeString": "Standard" },
//        "modifiedAttributes": [ {"attribute":"Hair State","status":"Wet"}, ... ] },
//      "preloadSlots": [], "version": 1 }
//
//  Only the config path and costumeString are touched. Everything else is
//  preserved verbatim, so injury/hair/backpack state survives a swap.
//
//  The rewrite keeps the byte length identical: the replacement is padded with
//  trailing spaces (JSON ignores them) so the FString length, the StrProperty
//  size and every enclosing struct size are unchanged. That keeps editing to a
//  memcpy, exactly like the bool and int paths.
// ============================================================================
#include "quarrysave.h"
#include <cstring>
#include <cstdio>

namespace quarry {

namespace {

// memmem is not in the MSVC CRT; this is a plain scan and the haystacks here
// are a few MB, so a smarter algorithm buys nothing measurable.
const void* memmem_compat(const void* hay, size_t hn, const void* nee, size_t nn)
{
    if (nn == 0 || hn < nn) return nullptr;
    const uint8_t* h = (const uint8_t*)hay;
    const uint8_t* n = (const uint8_t*)nee;
    const uint8_t* end = h + (hn - nn);
    for (const uint8_t* p = h; p <= end; ++p)
        if (p[0] == n[0] && memcmp(p, n, nn) == 0) return p;
    return nullptr;
}

// Asset layout, from the shipped pak tree:
//   base : /Game/Characters/Models/<Folder>/<Base>_CostumeData
//   50s  : /Game/Characters/DLC/Fifties/<Folder>/<Base>_50s_CostumeData
//   80s  : /Game/Characters/DLC/Eighties/<Folder>/<Base>_80s_CostumeData
// The folder matches the character id except Nick, whose folder is "Nicholas".
struct CharFolder { const char* prefix; const char* folder; };
const CharFolder kFolders[] = {
    { "Abigail", "Abigail" }, { "Dylan", "Dylan" }, { "Emma", "Emma" },
    { "Jacob",   "Jacob"   }, { "Kaitlyn", "Kaitlyn" }, { "Laura", "Laura" },
    { "Max",     "Max"     }, { "Nick",  "Nicholas" }, { "Ryan",  "Ryan"  },
};

std::string FindBetween(const std::string& s, const std::string& a,
                        const std::string& b, size_t from = 0)
{
    size_t i = s.find(a, from);
    if (i == std::string::npos) return "";
    i += a.size();
    size_t j = s.find(b, i);
    if (j == std::string::npos) return "";
    return s.substr(i, j - i);
}

// "CostumeConfig'/Game/.../X_CostumeData.X_CostumeData'" -> "/Game/.../X_CostumeData"
std::string PathFromConfig(const std::string& cfg)
{
    size_t q = cfg.find('\'');
    if (q == std::string::npos) return "";
    size_t e = cfg.find('\'', q + 1);
    if (e == std::string::npos) return "";
    std::string inner = cfg.substr(q + 1, e - q - 1);
    size_t dot = inner.rfind('.');
    return dot == std::string::npos ? inner : inner.substr(0, dot);
}

std::string AssetName(const std::string& path)
{
    size_t sl = path.rfind('/');
    return sl == std::string::npos ? path : path.substr(sl + 1);
}

bool EndsWith(const std::string& s, const char* suf)
{
    size_t n = strlen(suf);
    return s.size() >= n && s.compare(s.size() - n, n, suf) == 0;
}

// Minimal JSON string escaping; the values here are plain asset paths.
void AppendJsonStr(std::string& o, const std::string& v)
{
    o += '"';
    for (char c : v) {
        if (c == '"' || c == '\\') { o += '\\'; o += c; }
        else if (c == '\n') o += "\\n";
        else if (c == '\r') o += "\\r";
        else if (c == '\t') o += "\\t";
        else o += c;
    }
    o += '"';
}

} // namespace

// ---------------------------------------------------------------------------
bool CollectCostumes(SaveFile& sf, std::vector<CostumeVar>& out,
                     bool lastSectionOnly)
{
    out.clear();
    static const char kKey[] = "CurrentCostumeVariant";
    static const char kStr[] = "StrProperty";

    size_t first = 0;
    if (lastSectionOnly && !sf.sections.empty()) first = sf.sections.size() - 1;

    for (size_t si = first; si < sf.sections.size(); ++si) {
        Section& s = sf.sections[si];
        if (!InflateSection(s)) continue;
        const std::vector<uint8_t>& b = s.inflated;

        size_t pos = 0;
        while (pos + sizeof(kKey) < b.size()) {
            // locate the next occurrence of the key
            const uint8_t* hit = (const uint8_t*)memmem_compat(
                b.data() + pos, b.size() - pos, kKey, sizeof(kKey) - 1);
            if (!hit) break;
            size_t at = (size_t)(hit - b.data());
            pos = at + sizeof(kKey) - 1;

            // the Value tag follows; find its StrProperty type name
            const uint8_t* tp = (const uint8_t*)memmem_compat(
                b.data() + pos, (std::min)((size_t)256, b.size() - pos),
                kStr, sizeof(kStr) - 1);
            if (!tp) continue;
            size_t p = (size_t)(tp - b.data()) + sizeof(kStr) - 1;
            p += 1;           // NUL of the type FString
            if (p + 9 > b.size()) continue;
            p += 4;           // Size
            p += 4;           // ArrayIndex
            p += 1;           // HasPropertyGuid
            if (p + 4 > b.size()) continue;

            int32_t len;
            memcpy(&len, b.data() + p, 4);
            p += 4;
            if (len <= 0 || (size_t)len > b.size() - p) continue;

            std::string json((const char*)b.data() + p, (size_t)len - 1);
            if (json.find("costumeVariant") == std::string::npos) continue;

            std::string cfg = FindBetween(json, "\"config\":", "\",");
            if (cfg.empty()) cfg = FindBetween(json, "\"config\":", "\"\r\n");
            std::string path = PathFromConfig(cfg);
            if (path.empty()) continue;
            std::string asset = AssetName(path);

            CostumeVar cv;
            cv.json          = json;
            cv.configPath    = path;
            cv.costumeString = FindBetween(json, "\"costumeString\":", "\"", 0);
            {   // the helper stops at the first quote; take the quoted token
                size_t k = json.find("\"costumeString\":");
                if (k != std::string::npos) {
                    size_t q1 = json.find('"', k + 16);
                    size_t q2 = (q1 == std::string::npos) ? q1 : json.find('"', q1 + 1);
                    cv.costumeString = (q2 == std::string::npos) ? ""
                                     : json.substr(q1 + 1, q2 - q1 - 1);
                }
            }

            std::string base = asset;
            if (EndsWith(base, "_CostumeData")) base.resize(base.size() - 12);
            if (EndsWith(base, "_50s")) { cv.variant = "50s"; base.resize(base.size() - 4); }
            else if (EndsWith(base, "_80s")) { cv.variant = "80s"; base.resize(base.size() - 4); }
            cv.baseName = base;

            // pull out every {"attribute": X, "status": Y} pair
            {
                size_t k = 0;
                for (;;) {
                    k = json.find("\"attribute\"", k);
                    if (k == std::string::npos) break;
                    size_t q1 = json.find('"', json.find(':', k) + 1);
                    if (q1 == std::string::npos) break;
                    size_t q2 = json.find('"', q1 + 1);
                    if (q2 == std::string::npos) break;
                    std::string an = json.substr(q1 + 1, q2 - q1 - 1);
                    size_t sk = json.find("\"status\"", q2);
                    if (sk == std::string::npos) break;
                    size_t s1 = json.find('"', json.find(':', sk) + 1);
                    if (s1 == std::string::npos) break;
                    size_t s2 = json.find('"', s1 + 1);
                    if (s2 == std::string::npos) break;
                    cv.attrs.emplace_back(an, json.substr(s1 + 1, s2 - s1 - 1));
                    k = s2;
                }
            }

            for (const CharFolder& cf : kFolders) {
                size_t n = strlen(cf.prefix);
                if (base.size() >= n && base.compare(0, n, cf.prefix) == 0) {
                    cv.character = cf.folder;
                    cv.dlcCapable = true;      // Fifties/Eighties assets exist
                    break;
                }
            }
            if (cv.character.empty()) cv.character = base;

            // merge with an identical entry from another section
            CostumeVar* dst = nullptr;
            for (CostumeVar& e : out)
                if (e.baseName == cv.baseName && e.configPath == cv.configPath) { dst = &e; break; }
            if (!dst) { out.push_back(cv); dst = &out.back(); }
            dst->sectionIndex.push_back((int)si);
            dst->offset.push_back(p);
            dst->byteLen.push_back((size_t)len - 1);
        }
        DropInflated(s);
    }
    return !out.empty();
}

// ---------------------------------------------------------------------------
bool SetCostumeVariant(SaveFile& sf, const CostumeVar& cv, const std::string& variant)
{
    // Build the new asset path for the requested variant.
    std::string base = cv.baseName;
    std::string asset, dir;
    if (variant.empty()) {
        asset = base + "_CostumeData";
        dir   = "/Game/Characters/Models/" + cv.character;
    } else {
        asset = base + "_" + variant + "_CostumeData";
        dir   = std::string("/Game/Characters/DLC/") +
                (variant == "50s" ? "Fifties" : "Eighties") + "/" + cv.character;
    }
    std::string path = dir + "/" + asset;
    std::string cfg  = "CostumeConfig'" + path + "." + asset + "'";

    // Re-emit the JSON compactly with the new config, preserving the attribute
    // list verbatim so injury / hair / backpack state is not lost.
    std::string attrs;
    {
        size_t k = cv.json.find("\"modifiedAttributes\"");
        if (k != std::string::npos) {
            size_t lb = cv.json.find('[', k);
            int depth = 0;
            size_t i = lb;
            for (; i < cv.json.size(); ++i) {
                if (cv.json[i] == '[') ++depth;
                else if (cv.json[i] == ']') { if (--depth == 0) { ++i; break; } }
            }
            if (lb != std::string::npos && i > lb) {
                // strip whitespace between tokens
                std::string raw = cv.json.substr(lb, i - lb);
                bool inStr = false;
                for (size_t j = 0; j < raw.size(); ++j) {
                    char c = raw[j];
                    if (c == '"' && (j == 0 || raw[j-1] != '\\')) inStr = !inStr;
                    if (!inStr && (c == ' ' || c == '\t' || c == '\r' || c == '\n')) continue;
                    attrs += c;
                }
            }
        }
    }
    if (attrs.empty()) attrs = "[]";

    std::string out;
    out.reserve(cv.json.size());
    out += "{\"costumeVariant\":{\"costume\":{\"config\":";
    AppendJsonStr(out, cfg);
    out += ",\"costumeString\":";
    AppendJsonStr(out, cv.costumeString);
    out += "},\"modifiedAttributes\":";
    out += attrs;
    out += "},\"preloadSlots\":[],\"version\":1}";

    // Every section stores the same string at the same length; pad to match.
    for (size_t k = 0; k < cv.sectionIndex.size(); ++k) {
        size_t want = cv.byteLen[k];
        if (out.size() > want) return false;          // will not fit
        std::string padded = out;
        padded.append(want - out.size(), ' ');

        Section& s = sf.sections[cv.sectionIndex[k]];
        if (!InflateSection(s)) return false;
        size_t off = cv.offset[k];
        if (off + want > s.inflated.size()) return false;
        memcpy(s.inflated.data() + off, padded.data(), want);
        s.dirty = true;
    }
    return true;
}

// ---------------------------------------------------------------------------
bool SetCostumeFull(SaveFile& sf, const CostumeVar& cv,
                    const std::string& variant,
                    const std::string& costumeString,
                    const std::vector<std::pair<std::string, std::string>>& attrs)
{
    std::string base = cv.baseName, asset, dir;
    if (variant.empty()) {
        asset = base + "_CostumeData";
        dir   = "/Game/Characters/Models/" + cv.character;
    } else {
        asset = base + "_" + variant + "_CostumeData";
        dir   = std::string("/Game/Characters/DLC/") +
                (variant == "50s" ? "Fifties" : "Eighties") + "/" + cv.character;
    }
    std::string path = dir + "/" + asset;
    std::string cfg  = "CostumeConfig'" + path + "." + asset + "'";

    std::string out;
    out.reserve(cv.json.size());
    out += "{\"costumeVariant\":{\"costume\":{\"config\":";
    AppendJsonStr(out, cfg);
    out += ",\"costumeString\":";
    AppendJsonStr(out, costumeString);
    out += "},\"modifiedAttributes\":[";
    for (size_t i = 0; i < attrs.size(); ++i) {
        if (i) out += ',';
        out += "{\"attribute\":";
        AppendJsonStr(out, attrs[i].first);
        out += ",\"status\":";
        AppendJsonStr(out, attrs[i].second);
        out += "}";
    }
    out += "]},\"preloadSlots\":[],\"version\":1}";

    for (size_t k = 0; k < cv.sectionIndex.size(); ++k) {
        size_t want = cv.byteLen[k];
        if (out.size() > want) return false;
        std::string padded = out;
        padded.append(want - out.size(), ' ');
        Section& s = sf.sections[cv.sectionIndex[k]];
        if (!InflateSection(s)) return false;
        size_t off = cv.offset[k];
        if (off + want > s.inflated.size()) return false;
        memcpy(s.inflated.data() + off, padded.data(), want);
        s.dirty = true;
    }
    return true;
}

// ---------------------------------------------------------------------------
//  Vocabularies, harvested from 42 retail saves spanning the whole game. The
//  UI offers only these, so an edit cannot name a state the game has never
//  produced for that character.
// ---------------------------------------------------------------------------
namespace {
struct StateSet { const char* base; const char* const* states; };

const char* kSt_Laura[]  = { "Standard","Woods","WoodsNoEyepatch","Police",
                             "PoliceBandage","Return","dress", nullptr };
const char* kSt_Emma[]   = { "Standard","Overalls","underwear", nullptr };
const char* kSt_Jacob[]  = { "Standard","underwear", nullptr };
const char* kSt_Max[]    = { "Standard","Overalls","Police","Return", nullptr };
const char* kSt_Nick[]   = { "Standard","ReturnShot", nullptr };
const char* kSt_Bobby[]  = { "Standard","ShotFinger", nullptr };
const char* kSt_Jed[]    = { "NoGun","FaceSmash", nullptr };
const char* kSt_Plain[]  = { "Standard", nullptr };

const StateSet kStates[] = {
    { "LauraStandard",   kSt_Laura }, { "EmmaStandard",  kSt_Emma  },
    { "JacobStandard",   kSt_Jacob }, { "MaxStandard",   kSt_Max   },
    { "NickStandard",    kSt_Nick  }, { "BobbyStandard", kSt_Bobby },
    { "JedediahStandard",kSt_Jed   },
    { "AbigailStandard", kSt_Plain }, { "KaitlynStandard", kSt_Plain },
    { "DylanStandard",   kSt_Plain }, { "RyanStandard",  kSt_Plain },
    { "LauraPrologue",   kSt_Plain }, { "MaxPrologue",   kSt_Plain },
};

struct AttrSet { const char* attr; const char* const* states; };
const char* kA_Hair[]    = { "Standard","Wet","Damp","NoHat","Bandage","Return","underwear", nullptr };
const char* kA_Shoes[]   = { "LShoe_RShoe","Barefoot", nullptr };
const char* kA_Backpack[]= { "WithBackpack","NoBackpack","backpack", nullptr };
const char* kA_Eyepatch[]= { "eyepatch","NoEyepatch", nullptr };
const char* kA_Blood[]   = { "None","Bloody","BloodyDry", nullptr };
const char* kA_Injury[]  = { "Standard","Dirty","Bloody","BloodSoaked","MauledClean",
                             "BloodFaceBloodHands","Act3_Dirty","Act3_DriedBlood",
                             "Act4_DirtyBlood","Act6_Dirty","Act6_BloodSoak", nullptr };
const char* kA_Shotgun[] = { "NotStowed","Stowed","PumpShotgun","DoubleBarrelShotgun", nullptr };
const char* kA_Jacket[]  = { "On","Off", nullptr };
const char* kA_Wet[]     = { "Dry","Wet", nullptr };
const char* kA_Gun[]     = { "Gun","InHolster", nullptr };

const AttrSet kAttrs[] = {
    { "Hair State", kA_Hair }, { "shoes", kA_Shoes }, { "backpack", kA_Backpack },
    { "eyepatch", kA_Eyepatch }, { "Blood State", kA_Blood },
    { "Injury State", kA_Injury }, { "StowedShotgun", kA_Shotgun },
    { "DLC Jacket State", kA_Jacket }, { "Overalls Wet State", kA_Wet },
    { "Wet Shirt State", kA_Wet }, { "Gun", kA_Gun },
};
} // namespace

const char* const* CostumeStatesFor(const std::string& baseName)
{
    for (const StateSet& e : kStates)
        if (baseName == e.base) return e.states;
    return nullptr;
}

const char* const* AttributeStatesFor(const std::string& attribute)
{
    for (const AttrSet& e : kAttrs)
        if (attribute == e.attr) return e.states;
    return nullptr;
}

} // namespace quarry
