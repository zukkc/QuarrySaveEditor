# The Quarry — `SaveGameN.sav` format

Reverse-engineered from 42 retail saves (Aug 2024 – Aug 2026, ~100 KB to 2.3 MB),
plus the shipped `TheQuarry-Win64-Shipping` decompile. Little-endian throughout.
Engine is UE 4.26.

## Container

```
offset  type      field
0x00    u32       magic          0x53602673
0x04    u32       version        1 in every observed file
0x08    u32       jsonLen        byte length of metadata, NUL included
0x0C    char[]    json           UTF-8 JSON object, NUL-terminated

        // N checkpoint sections, back to back
        repeat {
          u32       index            0 in every observed file
          FString   mapName          "WoodlandRoad"
          FString   actName          "Prologue"
          u32       compressedLen    includes the SerializeCompressed header
          u32       uncompressedLen
          // UE4 FArchive::SerializeCompressed payload:
          i64       tag              PACKAGE_FILE_TAG 0x9E2A83C1
          i64       blockSize        0x20000 (131072)
          i64       totalCompressed
          i64       totalUncompressed
          struct { i64 compressed; i64 uncompressed; }
                    chunk[ceil(totalUncompressed / blockSize)]
          u8        zlibData[sum(chunk[].compressed)]
        }

        <trailer>
```

### compressedLen and the trailer — corrected

Two details only surfaced once a byte-exact writer was built and checked
against all 42 saves:

1. **`compressedLen` counts the SerializeCompressed blob *plus* the 4-byte
   `uncompressedLen` field that follows it.** Writing just the blob size is 4
   short. (Section 0 of `SaveGame0.sav`: field reads 48493, blob is 48489.)

2. **The trailer is not one fixed shape.** Most saves end with `u32 0` followed
   by the 32-hex digest (36 bytes). Others end with a full terminator *section*
   whose map and act are both the literal string `UNDEFINED` and whose lengths
   are zero, then the digest (72 bytes). 7 of the 42 reference saves use the
   second form.

The writer therefore treats everything after the last decodable section as an
opaque blob and re-emits it verbatim. That is byte-exact for both observed
shapes and immune to any variant not yet seen. With both fixes,
**42/42 saves rebuild byte-identically.**

`FString` = `i32 lenIncludingNul` followed by that many ANSI bytes, last one NUL.
A negative length would signal UTF-16; not observed, and rejected defensively.

Each chunk is an independent zlib stream (`78 9C`). Concatenating the inflated
chunks yields a standard UE4 `GVAS` blob:

```
GVAS 02 00 00 00  0A 02 00 00  04 00 1A 00 ...
"++UE4+Release-4.26"
```

Sections are chronological checkpoints. Count scales monotonically with story
progress — 2 in the prologue, 42 at the epilogue — and the last section always
matches `currentChapter`/`currentActName` in the JSON header.

### No thumbnails — confirmed against decompressed data

An earlier pass scanned only the raw file, which proves nothing: the sections
are zlib-compressed, so embedded imagery would have been invisible. Redone
properly against all 35.9 MB of *inflated* payload from `SaveGame0.sav`:

- zero hits for `\x89PNG`, JFIF/EXIF/raw JPEG markers, `DDS `, RIFF/WEBP, QOI
- the `BM` and `\x00\x00\x02\x00` hits are coincidental byte pairs, not headers
- zero hits for `Thumbnail`, `Screenshot`, `ImageData`, `ImageBytes`, `SaveImage`
- `Snapshot` occurs 24,808 times but every one is GameFlow blackboard state
  (`GFBlackboardSnapshot`, `LegacyGlobalBlackboardSnapshot`,
  `NamedGlobalBlackboardSnapshots`) — actor/variable state, not pixels

So the save carries no image data at all. The chapter art in the game's own load
UI must come from packaged assets keyed on the chapter id, not from the save.

## JSON metadata

Every key observed, with the value from `SaveGame0.sav`:

| key | example | notes |
|---|---|---|
| `bTelemetrySent` | `true` | |
| `saveId` | `"F061733D4463BA121A65F39F0D2C417B"` | 32 hex, uppercase, unique per save |
| `slotName` | `"SaveGame0"` | tracks the *original* slot, not the current filename |
| `lastSaveTimeString` | `"2026.08.09-22.08.43"` | `YYYY.MM.DD-HH.MM.SS` |
| `saveGameType` | `"SinglePlayer"` | |
| `lastSaveTime` | `1786313323` | Unix seconds |
| `totalPlayTime` | `21472` | seconds |
| `gameCompleteTime` | `0` | non-zero once finished |
| `gameflowVersion` | `0` | |
| `currentChapter` | `"Minivan"` | |
| `currentBaseCharacter` | `"Kaitlyn"` | empty in the epilogue save |
| `currentActName` | `"Act8A"` | `Prologue`, `Act1`..`Act10C`, `Epilogue` |
| `currentWolfPackMode` | `"LoneWolf"` | |
| `rewindLives` | `3` | Death Rewind charges (Deluxe edition) |
| `highestChunkIndexReferenced` | `28` | |
| `deadCharacters` | `[]` | empty across all 42 saves in this set |
| `history` | see below | |

### `history`

```json
[ { "c": "WoodlandRoad|Prologue", "r": [] },
  { "c": "",                      "r": ["Dylan|ToyRabbitD", "Kaitlyn|ToyRabbitK"] },
  { "c": "CabinsFinal|Act8A",     "r": [] } ]
```

`c` is `Chapter|Act` (empty on pure-record entries). `r` holds `Character|Flag`
records — collectibles (`ToyRabbitD`) and branch outcomes
(`fightingchris_bobbykillsryan`, `fightingchris_ryanbleedoutend`,
`fightingchris_laurastabbed`). `Character|None` appears as a placeholder.

The completed-playthrough save carries 41 history entries, 12 chapters, 14
unique records.

## Chapter ids seen

`WoodlandRoad`, `QuarryCamp`, `EndOfSummerCamp`, `RetrievingBags`, `CantLeave`,
`StoreRaid`, `WoodlandRomance`, `Boathouse`, `FirepitPlanning`,
`TreehouseDiscovery`, `OfficeReturn`, `IslandEscape`, `LodgeMedical`,
`RadioShack`, `WoodlandChased`, `CampCabinsAftermath`, `EmmaAlone`,
`LauraReturns`, `BeginFlashback`, `PrisonFlashbacks`, `FlashbackInterlude`,
`EscapingPrison`, `EndFlashback`, `Quarrymine`, `Hackettbasement`,
`HackettHouseRumble`, `MiddleStormShelter`, `ChrisUnleashed`, `MaxIsland`,
`Freakshowsitearrive`, `CabinsFinal`, `Minivan`, `ConspiracyTheorist`

Character ids: `Laura`, `Abigail`, `Emma`, `Jacob`, `Dylan`, `Kaitlyn`,
`Nicholas`, `Ryan`, `Max` (plus `Chris`, `Bobby` etc. in record flags).

## Other files in the folder

`OptionSettings.sav` and `OptionPCOnly.sav` start with `GVAS` (`0x53415647`) —
plain UE4 SaveGame objects, not this container. The tool detects and hides them.

## Inflated payload: UE4 GVAS property tree

Concatenating a section's inflated chunks yields a standard UE 4.26.2 SaveGame:

```
GVAS
  saveVer 2   pkgVer 522   engine 4.26.2   branch "++UE4+Release-4.26"
  customVersionFormat 3, 70 custom versions (FGuid + int32 each)
  class /Script/SMG026Runtime.SMG026SaveGameObject
```

`SMG026` is Supermassive's internal project number for The Quarry. Note the
engine is **4.26**, not 4.27.

### FPropertyTag

```
FString Name          // "None" terminates the property list
FString Type
i32     Size          // int32, NOT int64 - easy mistake, misaligns everything
i32     ArrayIndex
  StructProperty      -> FString StructName; FGuid StructGuid
  BoolProperty        -> u8 Value            (lives in the tag; value block is 0 bytes)
  Byte/EnumProperty   -> FString EnumName
  Array/SetProperty   -> FString InnerType
  MapProperty         -> FString KeyType; FString ValueType
u8      HasPropertyGuid
[FGuid  PropertyGuid]
u8      Value[Size]
```

`ArrayProperty(StructProperty)` is: `i32 Count`, then one inner `FPropertyTag`
describing the element struct, then `Count` struct bodies laid end to end.

FNames serialize as FStrings — save archives carry no name table.

### Object tree

```
SMG026SaveGameObject
└─ Data : CommonSMGSaveGameData                    (1,448,967 B)
   ├─ SaveVersion            : int
   ├─ GFSaveGameData         : GFSaveGameData      (1,099,635 B)
   │  ├─ LegacyGlobalBlackboardSnapshot : GFBlackboardNameValuePairSnapshot
   │  ├─ NamedGlobalBlackboardSnapshots : [GFNamedBlackboardSnapshot] x76
   │  ├─ NamedMirrorBlackboardSnapshots : [...]
   │  └─ StateMachineData    : GFActiveStateMachineSaveGameData
   ├─ LevelStreamingSaveData : LevelStreamingSaveGameData
   ├─ NamedActorData         : [struct] (340,983 B)
   └─ PlayerData             : [struct]
```

The `CommonSMGSaveGameData` / `CommonSMGSaveGamePlayerData` /
`CommonSMGSaveGameNamedActorData` names appear verbatim in the shipped
decompile around line 1243343 — reflection registration, which is the one thing
Hex-Rays did preserve.

### Blackboards

`GFNamedBlackboardSnapshot` = `{ FString BlackboardName; GFBlackboardSnapshot Snapshot }`,
and each snapshot splits into:

- `NameValuePairs` — elements carry a literal `Name` string
- `VarRefValuePairs` — elements carry a `VariableReference` holding an
  `ObjectProperty`; the path tail (after the last `:`) is the variable name

Both fan out into typed buckets: `Bools`, `Ints`, `Floats`, `Strings`, `Names`,
`Enums`, `Flags`, `Tags`, `Timers`, `DataStreams`, `DataBlobs`.

76 blackboards. Global ones: `GameState`, `Gameplay`, `CharacterStates`,
`Relationships`, `RunthroughCollectables`, `TarotVisitedStatus`, `WolfPack`,
`MovieMode`, `GameStatsSaveGame`, `DEPState`, `TutorialsState`, `PauseMapBB`,
`Prototypes`, `RestoreActionsP1/P2`, plus audio buses. The rest are
per-chapter `<chapter>_variables` (e.g. `woodlandroad_variables`,
`hackettbasement_variables`) matching the chapter ids above.

### What's actually in there

`GameState / VarRefValuePairs`:

```
bAct4Variant_JacobDrowned                 False
bAct6Variant_RyanCutDylansArmOff          True
bAct8Variant_LauraShotTravisToEscape      False
bAct9Variant_TravisGrabsLaura             False
bAct10Variant_SilasEnding                 False
bAct10Variant_KaitlynAndDylanAtTheLodge   True
bInterruptSuccess                         False
HighestChunkRequired                      28
<objective>  SMG_OBJECTIVE_ACT8_GETTHEMINIVANWORKING_000001
```

`Relationships / NameValuePairs/Strings` — 53 directed pairs, each a JSON
string blob `{"currentAdjustment": N}`. Directed, so `Laura_Max` (+5) and
`Max_Laura` (+10) are independent. Observed range roughly -25..+40.

`RunthroughCollectables / NameValuePairs/Bools` — 159 entries, prefixed:

| prefix | meaning |
|---|---|
| `ClueCollectableSMG026_Clue_` | evidence (20 in a completed run) |
| `TarotCardCollectableSMG026_` | tarot cards (11) |
| `PathChosenDataSMG026_EventN_CauseX` | branch decisions (67) |
| `MapLocationDataSMG026_MapLocation_` | discovered locations (15) |
| `..._CollectableViewed` | seen-in-menu flag |

`TarotVisitedStatus / VarRefValuePairs/Flags` — 22 `f_Visited<Card>` entries.

This is the real edit surface: deaths, relationship values, collectibles and
branch flags all live here, not in the JSON header.

## BlackboardDataBlob — solved

`KW_Location`, `KW_LastKnownPosition` and `KW_Transform` are `StructProperty`
values whose struct name is `BlackboardDataBlob`. It is **not** opaque: it is a
nested GVAS property list wrapping a byte array.

```
FString  "RawBlob"
FString  "ArrayProperty"
i32      Size
i32      ArrayIndex
FString  "ByteProperty"     inner element type
u8       hasPropertyGuid
i32      count              payload length in bytes
u8       payload[count]
FString  "None"
```

`count` is 12 or 40, and the payload is plain little-endian floats in Unreal
units (centimetres):

| count | type | layout |
|---|---|---|
| 12 | `FVector` | X, Y, Z |
| 40 | `FTransform` | Quat X Y Z W, Translation X Y Z, Scale X Y Z |

Worked example — a 109-byte `KW_Transform`, payload at offset 0x3C:

```
00000000 00000000 00000000 0000803F   quat  = (0, 0, 0, 1)   identity
3690DB46 3EBDB046 843EAA45            trans = (28104.1, 22622.6, 5447.8)
0000803F 0000803F 0000803F            scale = (1, 1, 1)
```

Both are fixed width, so they patch in place like every other value here.

### Where they live

Every one of the 77 blobs in a late-game save sits in **`NamedActorData`**, not
in the global blackboards — one snapshot per actor. Walking that array yields
the owner name, which is what makes the values meaningful:

```
Abigail   KW_Location          (28503, 17599, 5603)
Dylan     KW_Location          (28551, 17465, 5601)
Kaitlyn   KW_Location          (28535, 17690, 5600)
L_DylanDefense_A  KW_Transform (28104, 22623, 5448)
```

A save carries 76 actor snapshots: the playable characters (two blobs each,
location plus last-known), scripted position markers prefixed `L_`, and a long
tail of doors, cardboard boxes and ambience emitters.

## Collectibles — only what was found

`RunthroughCollectables` contains an entry **only for things actually
collected**. There are no `false` rows for undiscovered clues or tarot cards;
the name/value pair simply does not exist. Every boolean in the blackboard is
`true`.

Confirmed against a live readout: a save reporting 10/22 tarot in game carries
exactly ten `TarotCardCollectableSMG026_*` entries, and their names match the
in-game card names one for one (Temperance, Star, Magician, Strength, Hermit,
Moon, Chariot, Wheel of Fortune, Emperor, Sun).

Id shapes:

```
TarotCardCollectableSMG026_<Card>
ClueCollectableSMG026_Clue_<Name>
ClueUpdateCollectableSMG026_Clue_<Name>_Update<N>
MapLocationDataSMG026_MapLocation_<Place>
EvidenceCollectableSMG026_Evidence_<Name>_<scene>
<Name>_CollectableViewed
PathChosenDataSMG026_Event<N>_Cause<A|B>[_Effect<N><A|B|C>]
```

The consequence for editing is structural: un-collecting is a one-byte flip,
but **collecting requires inserting a pair**, which grows the blob and forces
every enclosing `Size` field to grow with it. The containment chain is:

```
Data > GFSaveGameData > NamedGlobalBlackboardSnapshots
     > [BlackboardName == "RunthroughCollectables"] > Snapshot
     > NameValuePairs > Bools
```

Element layout, matching what the game writes:

```
FString "Name"  | FString "NameProperty" | i32 Size | i32 ArrayIndex
u8 hasGuid      | FString <collectible id>
FString "Value" | FString "BoolProperty" | i32 0    | i32 0
u8 boolValue    | u8 hasGuid
FString "None"
```

Insert, bump the array count, add the delta to each enclosing `Size`, and let
the rebuild re-deflate the section. Verified on 40 of the 42 reference saves
(the other two already hold every id the catalogue knows).

## Relationships

The `Relationships` blackboard holds 50 directed pairs, each a `StrProperty`
containing `{"currentAdjustment": N}` pretty-printed with tabs and CRLF. The
same-length padding rule applies: `{"currentAdjustment":-100}` is 26 characters
and the stored string is 29, so every value in range fits without resizing.

## The trailing digest — narrowed, still unsolved

32 lowercase hex chars, unique per file. Ruled out so far:

- plain MD5 over every start offset `0..0x800` against ends `L-36`, `L-32`, `L`
- plain MD5 over every end offset in the last 64 bytes for starts `0`, `12`, `0x54E`
- MD5 of the JSON alone (with and without the NUL)
- MD5 of the concatenated *decompressed* section payloads
- MD5 of `json + decompressed`, of individual sections
- MD5 of `saveId`, `slotName`, `lastSaveTimeString`, and concatenations, in
  both ANSI and UTF-16LE
- SHA-1 truncated to 16 bytes, and SHA-256 truncated to 16 bytes, over the same
  full offset sweeps (prompted by the self-contained SHA-1 in GX2's `upak.cpp`,
  since UnrealPak uses SHA-1 for index hashing — but it isn't this)

So it is salted, keyed, or a non-MD5 construction. The shipped decompile is not
much help: Hex-Rays only preserved RTTI/reflection type names, so the JSON
writer's string literals and the hashing call site aren't greppable — none of
`rewindLives`, `slotName`, `MD5`, or the `0x53602673` magic appear anywhere in
the 9.4 M-line dump.

**This is why v1 is copy-only.** Any byte edit invalidates a checksum that can't
be regenerated. Whole-file `CopyFile`/`MoveFile` preserves it by construction,
which is exactly what the manual rename workflow already relied on.

### It is MD5 of a *string*, not of the file

Found in the decompile by searching for hash initialisation constants rather
than strings (the dump has no string literals, but constants survive):

| address | what it is |
|---|---|
| `sub_142460FD0` | five-word init `67452301 EFCDAB89 98BADCFE 10325476 C3D2E1F0` — **SHA-1** |
| `sub_14153D220` | four-word MD5 init, `Final`, then 16 iterations of `L"%02x"` |
| `sub_14153D340` | wrapper taking a **wide string**, converts to ANSI, calls the above |

`sub_14153D220` is UE4's `FMD5::HashAnsiString` shape exactly: MD5 → 16 bytes →
lowercase `%02x` ×16 → a 32-character FString. That matches the trailer's format
precisely, so **the digest is an MD5 rendered by this routine**.

The important consequence is the wrapper's signature: it hashes a *string*,
after a TCHAR→ANSI conversion. That is why no range of file bytes ever matched —
the input is text that is built in memory, not a slice of the file.

Ruled out since: the stored JSON exactly as written (with and without its NUL),
a re-condensed round-trip of it, and UE4 pretty-printed variants with tab
indentation under both `\r\n` and `\n` terminators, each tested against all 42
reference saves. So the hashed string is not simply the metadata JSON.

Call sites for the MD5 helpers cluster in `sub_141B23400` /
`sub_141B254C0` / `sub_141B260E0` / `sub_141B28C70`, which are cloud-sync jobs
(`FCloudDataDownloadJob::OnChunkDownloadComplete` is named in an adjacent log
string, and one of them assembles downloaded chunks with `memcpy` before
hashing). That raises a real possibility that the trailer is the checksum the
*cloud save* system uses, computed over a string built for upload rather than
over the local file.

The local writer is not in the dump: all three references to the magic
(`1398810227`) are read paths, using the `FArchive` "read if buffered, else
call Serialize" pattern with the byte-swapped variant `1931894867` for
big-endian. Finding the writer needs the real executable, not this decompile.

### Steam ID salt — ruled out

Tested `76561197984341766` as a salt in every plausible encoding: decimal
string, account ID (`24076038`), lowercase and uppercase hex, `[U:1:N]`,
`STEAM_0:Y:Z`, and the raw 64-bit and 32-bit values in both byte orders — each
ASCII and UTF-16LE, each prepended and appended, over five candidate regions,
under MD5, SHA-1 and SHA-256, plus HMAC under all of them. No match.

There is also a structural argument against a per-account salt: `saveId` is
already a GUID and is *constant across all 42 saves* (`F061733D4463BA121A65F39F0D2C417B`),
so it identifies the playthrough. A per-user salt would be redundant with a
value the file already carries in the clear.

### Evidence the digest may never be verified

The save-metadata reader is at `sub_1414CA...` in the decompile (three xrefs to
the magic as decimal `1398810227`, at lines 4371490 / 4371864 / 4372151). The
load path does this and only this:

```
read u32 magic     -> must equal 0x53602673, else return 5
read u32 version   -> must equal 1,          else return 5
sub_14235E340()    -> read the JSON FString
sub_1414D19A0()    -> parse it; on failure return 7, on success return 1
```

It never seeks to the tail and never reads the 32 hex bytes. That is the path
that populates the load menu, so it isn't proof about the full-load path, but
combined with the digest resisting every standard construction it raises a real
possibility that the field is written for telemetry or dedupe and never checked.

The `2653586369` (`0x9E2A83C1`) hits are UE4's generic
`FArchive::SerializeCompressed`, not game code — no help there.

### Where to pick this up next session

1. Load the real `.exe` in IDA/Ghidra (not the decompile dump) and search for
   the immediate `0x53602673`. The writer is the xref that stores it at offset 0.
2. From the writer, walk forward to whatever consumes the buffer after the last
   section — that call site is the digest.
3. Candidates worth testing once the call site is known: UE4's `FMD5` with an
   appended salt string, `FSHA1` truncated to 16 bytes, `FCrc` variants folded
   to 128 bits, or a keyed construction seeded from `saveId`.
4. Cheap parallel experiment that needs no RE at all: load an edited save and
   see whether the game rejects it. If the digest is written but never
   verified, editing unlocks immediately and the whole question becomes moot.

**Experiment 4 is now a menu item.** Right-click a save → *Create digest-test
copy* produces a file that is byte-identical to the original except for one
character of the digest. Load it: if the game accepts it, the digest is never
validated and steps 1–3 are unnecessary. This isolates the digest as the only
variable, unlike loading an edited save, where a rejection could equally be
caused by the content change.

### Additional constructions ruled out

Once a byte-exact writer existed, the exact bytes were known, which makes the
elimination exhaustive rather than approximate. Also tried and failed:
concatenated raw compressed payloads; concatenated whole section blocks
(with and without the JSON prefix); the full inflated stream; JSON + inflated;
per-section MD5 digests chained as raw bytes and as hex; and per-inflated-section
MD5 chains — each under MD5, SHA-1 and SHA-256.

Since no contiguous range and no composite of the file's own bytes reproduces
it, the input must include something not present in the file: a key or salt
embedded in the executable, or runtime state. The shipped decompile carries no
constants, so this is not solvable from it.

Beyond the earlier sweeps: salted MD5 with the key prepended and appended
(`saveId`, lowercase `saveId`, `slotName`, `SaveGame0`, `TheQuarry`, `SMG026`,
`Quarry`, `lastSaveTimeString`, `lastSaveTime`) in both ANSI and UTF-16LE;
HMAC-MD5 under all of those keys; hashing the buffer with the digest field
replaced by a placeholder (`00`, space, `FF`, `'0'`); and CRC32/Adler32 pairs
packed to 128 bits in both byte orders and both orderings.

Statistically the 42 digests look like a hash, not a GUID: nibble frequencies
are uniform (~84 expected, observed 70–103) and there is no version nibble at
position 12 or variant marker at 16, unlike `saveId`, which is a genuine GUID
(`B` at position 12 in all 42, and constant across a playthrough — it identifies
the *run*, not the file).
