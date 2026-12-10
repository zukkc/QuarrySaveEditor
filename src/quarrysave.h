// ============================================================================
//  quarrysave.h - The Quarry (PC, UE 4.26.2) save container.
//
//  CONTAINER (little-endian):
//    u32  magic 0x53602673 | u32 version 1 | u32 jsonLen | char json[jsonLen]
//    N x Section
//    u32  0 | char digest[32]      lowercase hex
//
//  Section:
//    u32     index (always 0)
//    FString mapName | FString actName
//    u32     compressedLen | u32 uncompressedLen
//    i64     PACKAGE_FILE_TAG 0x9E2A83C1
//    i64     blockSize 0x20000
//    i64     totalCompressed | i64 totalUncompressed
//    { i64 c; i64 u } chunk[ceil(totalUncompressed / blockSize)]
//    u8      zlibData[sum(chunk[].c)]
//
//  Inflating a section's chunks yields a UE4 GVAS SaveGame whose class is
//  /Script/SMG026Runtime.SMG026SaveGameObject, carrying 76 GameFlow
//  blackboards - the real story state. See FORMAT.md.
//
//  THE DIGEST IS UNSOLVED. Ruled out: plain MD5/SHA-1[:16]/SHA-256[:16] over
//  every start offset 0..0x800 and every end in the last 64 bytes, raw and
//  decompressed; salted and HMAC variants against saveId/slotName/timestamps in
//  ANSI and UTF-16; placeholder-field hashing; CRC32/Adler32 packings.
//
//  Consequence for writes: a rebuilt file carries a digest we cannot recompute,
//  so the game MAY reject it. Therefore nothing here ever mutates a source
//  file. Edits always produce a new buffer, the catalog stores originals as
//  immutable content-addressed blobs, and edited saves are flagged so they can
//  be told apart and reverted.
// ============================================================================
#pragma once
#include <string>
#include <vector>
#include <cstdint>

namespace quarry {

static const uint32_t kMagic     = 0x53602673u;
static const uint32_t kMagicGVAS = 0x53415647u;   // "GVAS" - OptionSettings.sav
static const int64_t  kPkgTag    = 0x9E2A83C1;
static const int64_t  kBlockSize = 0x20000;

// ---------------------------------------------------------------------------
enum class ParseResult {
    Ok, FileNotFound, TooSmall, WrongMagic, IsOptionsFile, BadJson, TruncatedBody
};

struct HistoryEntry {
    std::string chapter, act;
    std::vector<std::string> records;
};

// A checkpoint. rawCompressed keeps the game's original bytes so unedited
// sections are re-emitted verbatim rather than recompressed.
struct Section {
    std::string mapName, actName;
    uint32_t    index = 0;
    int64_t     totalUncompressed = 0;
    std::vector<uint8_t> rawCompressed;   // chunk table + payload, as-is
    std::vector<int64_t> chunkComp, chunkUncomp;

    // Filled on demand by InflateSection(); dropped by DropInflated().
    std::vector<uint8_t> inflated;
    bool inflatedValid = false;
    bool dirty         = false;           // inflated was edited -> recompress
};

// ---------------------------------------------------------------------------
//  GVAS property view (read-only offsets into Section::inflated)
// ---------------------------------------------------------------------------
enum class PropKind { Unknown, Bool, Int, Float, Str, Name, Struct, Array, Enum, Object };

struct PropRef {
    std::string name;
    std::string type;
    PropKind    kind = PropKind::Unknown;
    int32_t     size = 0;
    size_t      valueAt = 0;   // offset of the value block
    size_t      tagAt   = 0;   // offset of the tag's inline bool byte (Bool only)
    size_t      sizeAt  = 0;   // offset of the tag's int32 Size field
    std::string structName, innerType;
};

// A character's costume, stored as a JSON blob in a StrProperty. The JSON names
// the CostumeData asset plus per-character attributes (injury, hair, shoes,
// backpack, death state).
//
// Rewrites keep the byte length identical by re-emitting the JSON compactly and
// padding with spaces, so the StrProperty size and every enclosing struct size
// stay untouched - the same in-place trick the fixed-width values use. The
// source JSON is pretty-printed with tabs and CRLF, so there is plenty of slack.
struct CostumeVar {
    std::string character;      // "Abigail", derived from the asset path
    std::string costumeString;  // "Standard", "Overalls", ...
    std::string configPath;     // /Game/Characters/Models/Abigail/AbigailStandard_CostumeData
    std::string baseName;       // "AbigailStandard"
    std::string variant;        // "", "50s", "80s"
    bool dlcCapable = false;    // matched a known character folder, so 50s/80s exist
    std::string json;           // the full original value
    // "Injury State" -> "Dirty", "shoes" -> "Barefoot", ...
    std::vector<std::pair<std::string, std::string>> attrs;
    std::vector<int>    sectionIndex;
    std::vector<size_t> offset;     // offset of the FString char data
    std::vector<size_t> byteLen;    // char count (excluding NUL) per section
};

// A KW_* spatial value. Stored as a StructProperty named BlackboardDataBlob,
// which is NOT opaque: it is a nested GVAS property list holding a byte array.
//
//   FString "RawBlob" | FString "ArrayProperty" | i32 Size | i32 ArrayIndex
//   FString "ByteProperty" | u8 hasGuid | i32 count | u8 payload[count]
//   FString "None"
//
// payload is 12 bytes for an FVector (X Y Z) and 40 for an FTransform
// (FQuat x y z w, FVector translation, FVector scale), both plain little-endian
// floats in centimetres. Fixed width, so they patch in place.
enum class BlobKind { Unknown, Vector, Transform };

struct BlobVar {
    std::string blackboard;     // "GameState", an actor name, ...
    std::string name;           // KW_Location / KW_LastKnownPosition / KW_Transform
    BlobKind    kind = BlobKind::Unknown;
    float       f[10] = {0};    // Vector: [0..2]; Transform: quat[0..3] pos[4..6] scale[7..9]
    int         count = 0;      // floats present
    std::vector<int>    sectionIndex;
    std::vector<size_t> offset; // offset of the float payload
};

// One directed relationship, stored as a StrProperty holding
// {"currentAdjustment": N}. Rewritten with the same-length padding rule.
struct RelationVar {
    std::string name;           // Relationship_Laura_Max
    std::string from, to;
    int         value = 0;
    std::vector<int>    sectionIndex;
    std::vector<size_t> offset;
    std::vector<size_t> byteLen;
};

// One editable variable discovered in a blackboard.
struct EditableVar {
    std::string blackboard;    // "GameState"
    std::string name;          // "bAct6Variant_RyanCutDylansArmOff"
    PropKind    kind = PropKind::Bool;
    // Byte offset of the value inside the *inflated* blob, per section.
    // Parallel arrays: sectionIndex[i] holds offset[i].
    std::vector<int>    sectionIndex;
    std::vector<size_t> offset;
    // Current value (read from the last section that carries it)
    bool   bVal = false;
    int32_t iVal = 0;
    float  fVal = 0.f;
};

// ---------------------------------------------------------------------------
struct SaveFile {
    ParseResult result = ParseResult::Ok;
    uint32_t    version = 0;

    std::string  jsonRaw;        // exact bytes, NUL included
    std::vector<Section> sections;
    // Everything after the last decodable section, kept verbatim. Observed in
    // two forms: a bare u32 0, or a terminator section with map/act set to
    // "UNDEFINED" and zero lengths. Preserving it opaquely is byte-exact for
    // both and immune to any variant we haven't seen.
    std::vector<uint8_t> trailer;
    std::string  digest;
    bool         digestPresent = false;

    // --- decoded JSON ---
    std::string saveId, slotName, lastSaveTimeString, saveGameType;
    std::string currentChapter, currentBaseCharacter, currentActName, currentWolfPackMode;
    int64_t lastSaveTime = 0, totalPlayTime = 0, gameCompleteTime = 0;
    int64_t rewindLives = 0, highestChunkIndex = 0, gameflowVersion = 0;
    bool    telemetrySent = false;
    std::vector<std::string> deadCharacters;
    std::vector<HistoryEntry> history;
    int chaptersVisited = 0, recordCount = 0;

    uint64_t fileSize = 0;

    bool ok() const { return result == ParseResult::Ok; }
};

// --- reading ---------------------------------------------------------------
ParseResult ParseBuffer(const uint8_t* data, size_t len, SaveFile& out);
ParseResult ParseFile  (const std::wstring& path, SaveFile& out);
bool ReadWholeFile(const std::wstring& path, std::vector<uint8_t>& out);
bool WriteWholeFile(const std::wstring& path, const uint8_t* d, size_t n);

// Inflate one section's chunks into Section::inflated. Cheap to call twice.
bool InflateSection(Section& s);
void DropInflated(Section& s);

// --- editing ---------------------------------------------------------------
// Scan every section for the named-variable set we know how to edit safely:
// Bool/Int/Float values, which are fixed-width and can be patched in place
// without reserializing the property tree.
// lastSectionOnly scans just the final checkpoint - enough to *display* current
// values, and ~26x cheaper than inflating every section. Applying an edit needs
// the full scan so every section carrying the variable gets patched.
bool CollectEditableVars(SaveFile& sf, std::vector<EditableVar>& out,
                         bool lastSectionOnly = false);

// Apply a value to every section that carries the variable, marking them dirty.
bool SetVarBool (SaveFile& sf, const EditableVar& v, bool value);
bool SetVarInt  (SaveFile& sf, const EditableVar& v, int32_t value);
bool SetVarFloat(SaveFile& sf, const EditableVar& v, float value);

// Rewrite an integer field in the JSON header (e.g. rewindLives).
bool SetJsonInt(SaveFile& sf, const char* key, long long value);

// Blackboard byte ranges within an inflated section, so other collectors can
// attribute a raw offset to the blackboard that contains it.
struct BBRange { std::string name; size_t begin, end; };
bool GetBlackboardRanges(const std::vector<uint8_t>& blob, std::vector<BBRange>& out);
// Same for NamedActorData, whose per-actor snapshots hold every KW_ spatial
// value: characters, props, doors and set dressing.
bool GetActorRanges(const std::vector<uint8_t>& blob, std::vector<BBRange>& out);

// Spatial values (spawn point, last known position, full transform).
bool CollectBlobVars(SaveFile& sf, std::vector<BlobVar>& out,
                     bool lastSectionOnly = false);
bool SetBlobFloats(SaveFile& sf, const BlobVar& bv, const float* f, int count);

// Directed relationship adjustments.
bool CollectRelations(SaveFile& sf, std::vector<RelationVar>& out,
                      bool lastSectionOnly = false);
bool SetRelation(SaveFile& sf, const RelationVar& rv, int value);

// Add a boolean name/value pair to the RunthroughCollectables blackboard.
//
// The save only ever stores collectibles that were actually found - there are
// no false entries - so marking something as collected means *inserting* a
// pair, not flipping one. That grows the blob, so every enclosing Size field
// and the array count are patched, and the section is re-deflated on rebuild.
//
// Applies to the final checkpoint only, which is the state the game resumes.
bool AddCollectible(SaveFile& sf, const std::string& name, bool value = true);

// Names seen across retail saves, for offering things not yet collected.
const char* const* KnownCollectibles();   // nullptr-terminated, full ids

// Find every CurrentCostumeVariant string in the save.
bool CollectCostumes(SaveFile& sf, std::vector<CostumeVar>& out,
                     bool lastSectionOnly = false);

// Swap a costume to a variant ("" = base/original, "50s", "80s"). Returns false
// if the rewritten JSON will not fit in the original byte length.
bool SetCostumeVariant(SaveFile& sf, const CostumeVar& cv, const std::string& variant);

// Rewrite variant, costume state and attribute statuses in one pass. Same
// same-length padding rule: false if the result will not fit.
bool SetCostumeFull(SaveFile& sf, const CostumeVar& cv,
                    const std::string& variant,
                    const std::string& costumeString,
                    const std::vector<std::pair<std::string, std::string>>& attrs);

// Known-good vocabularies, harvested from retail saves across the whole game.
// Returns nullptr-terminated arrays, or nullptr when nothing is known.
const char* const* CostumeStatesFor(const std::string& baseName);
const char* const* AttributeStatesFor(const std::string& attribute);

// Re-emit the whole container. Sections not marked dirty keep their original
// compressed bytes byte-for-byte; dirty ones are recompressed with the same
// 0x20000 block size the game uses. The digest is copied through unchanged -
// it cannot be recomputed, so the result is flagged as unverified upstream.
bool Rebuild(const SaveFile& sf, std::vector<uint8_t>& out);
// Regenerate the trailing MD5 digest after rebuilding.
bool RepairDigest(std::vector<uint8_t>& data, SaveFile& sf);

// Flip one character of the stored digest, leaving every other byte identical.
// If the game still loads the result, the digest is provably not validated and
// editing is unconditionally safe; if it refuses, the digest matters. This is
// the cheapest decisive experiment available and needs no reverse engineering.
bool CorruptDigest(SaveFile& sf);

// --- presentation ----------------------------------------------------------
std::string PrettyChapter(const std::string& id);
std::string PrettyAct(const std::string& id);
std::string PrettyCharacter(const std::string& id);
std::string PrettyMode(const std::string& id);
std::string PrettyVarName(const std::string& id);   // bAct6Variant_RyanCut... -> readable
std::string FormatPlayTime(int64_t seconds);
std::string FormatSaveTime(const std::string& raw);

std::wstring Widen(const std::string& s);
std::string  Narrow(const std::wstring& s);
std::string  Sha256Hex(const uint8_t* d, size_t n);

} // namespace quarry
