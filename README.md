# Quarry Save Manager 2

Catalog-based save manager and editor for The Quarry (PC).

The game keeps one live slot, `SaveGame0.sav`. This keeps a library of states,
each with a note, and swaps them in on a double-click. No more renaming files by
hand.

- Format spec and RE notes: [FORMAT.md](FORMAT.md)
- Payload decoder (CLI): [tools/decode/qsdump.py](tools/decode/qsdump.py)

## What changed from v1

- **Catalog instead of filenames.** Saves are stored as immutable
  content-addressed blobs (`blobs/<sha256>.sav`) with notes and cached metadata
  in `catalog.json`. The note is data, not a filename — no more
  `SaveGame 07 camp fire split.sav`.
- **Tiles plus an info panel.** Double-click a tile to load it. Delete is an X
  on the tile itself. Details and editing live in the right-hand panel, so
  there is no editor dialog and only three toolbar buttons.
- **Every dialog is themed.** `MessageBox` is gone; confirm, prompt, and the
  editor are custom windows painted from the same palette, so nothing flashes
  white in dark mode.
- **Editing.** Story-variant flags and rewind lives, via a real inflate →
  patch → deflate → rebuild pipeline.

## Where your files go

**Your game folder is never modified**, apart from `SaveGame0.sav` when you
load a save. Import *copies* into the catalog and leaves every original
`SaveGame NN whatever.sav` exactly where it is — so seeing no change in
`...\TheQuarry\Saved\SaveGames` after an import is correct, not a failure.

The catalog path is shown in the window header, and right-click → **Open
catalog folder** opens it.

## Catalog layout

```
%LOCALAPPDATA%\QuarrySaveManager\Catalog\
  catalog.json          notes + cached metadata
  blobs\<sha256>.sav    immutable save bytes
```

Content addressing means capturing the same state twice collapses to one blob
instead of two near-identical multi-megabyte files, and a note change never
rewrites a save. `catalog.json` is written to a temp file and swapped, so a
crash mid-write can't destroy the database.

## Using it

**Import folder…** does the one-time migration: every `SaveGame*.sav` next to
`SaveGame0.sav` gets imported, with the filename becoming the note
(`SaveGame 07 camp fire split.sav` → `camp fire split`). Originals are left
exactly where they are — nothing is moved or deleted.

**Capture current** stores the live slot with a note, pre-seeded with the
current chapter name.

**Double-click** any tile to load it. The live slot is captured to the catalog
first, so the state you were on is never lost.

Keys: `Ctrl+S` capture · `F2` edit note · `Del` delete · `F5` rescan ·
arrows/Home/End navigate · Enter loads.

### Two steps, on purpose

Editing writes to the **catalog**, not to the game. To actually play an edited
save you double-click it, exactly like any other entry. After a save-as or an
overwrite the app now offers to do that for you, so the second step is not
something you have to remember.

Restoring works the same way: double-click any earlier entry and the game is
back at that point. Your current state is captured first, so a wrong branch is
never lost — it just becomes another entry.

### Safety

- Loading is blocked only when `SaveGame0.sav` is genuinely locked by another
  process. Earlier builds refused whenever the game *process* existed, which
  was wrong: The Quarry keeps the file closed between writes, so it can be
  replaced (or renamed) while the game runs. The check now probes with the
  sharing mode a replace actually needs, so a merely-running game gives an
  overridable warning instead of a refusal.
- That warning is still worth heeding: the running game holds the previous save
  in memory and writes it back at its next checkpoint, silently undoing the
  swap. Quit to the main menu first.
- Loading always captures the current slot first.
- Delete confirms, and says so explicitly if you're deleting the catalog copy
  of the currently-loaded save (it does not touch `SaveGame0.sav`).
- Blobs are immutable. The editor writes a *new* entry; the original is never
  modified, so reverting is just loading the parent again.

## Editing, and its one caveat

Select a save and the right panel shows its details plus the editable state:
rewind lives as a stepper, and the named story-variant flags
(`bAct6Variant_RyanCutDylansArmOff` and friends) as toggles. Changed rows turn
amber, and three buttons appear at the foot of the panel:

- **Revert** — discard pending changes
- **Save as copy** — write a new catalog entry, badged **EDITED**
- **Overwrite** — replace this entry's contents, keeping its note and place

Changes are never auto-applied. Blobs are immutable, so *Overwrite* writes a new
blob, repoints the entry and drops the old blob once nothing references it.

Panel loading scans only the last checkpoint to read current values — roughly
26x cheaper than inflating every section. Applying an edit re-scans in full so
every section carrying a flag is patched consistently.

**The container ends with a 32-hex digest that cannot be regenerated.** It is
now confirmed to be an MD5 rendered by UE4's `FMD5::HashAnsiString` (found in
the decompile via the MD5 init constants), and its wrapper hashes a *string*,
not a byte range — which is why no slice of the file ever matched. What string
is still unknown. FORMAT.md lists everything ruled out — plain MD5/SHA-1/SHA-256 truncations over every
plausible byte range, salted and HMAC variants, placeholder hashing,
CRC32/Adler32 packings. So an edited save carries a digest that no longer
matches its contents, and **the game may reject it.**

### The decisive experiment: right-click → Create digest-test copy

This makes a copy that is **byte-identical except for one character of the
digest**. Nothing else differs — same content, same everything.

Load it in the game:

- **It loads** → the digest is never validated, and editing is unconditionally
  safe. The whole question closes.
- **It refuses** → the digest is checked, and edits need the digest solved first.

That is a cleaner test than loading an edited save, because an edited save
changes content *and* invalidates the digest, so a failure would not tell you
which one the game objected to. This isolates the digest as the only variable.

There is already some evidence in favour: the save-metadata reader in the
decompile checks the magic and the version, reads the JSON, and returns — it
never seeks to the tail or reads the digest at all. See FORMAT.md.

Editing is done in place on fixed-width values: `BoolProperty` stores its value
in the property *tag*, and Int/Float values are 4 bytes, so nothing needs
reserializing and no offsets shift. A flag present in all 26 sections is patched
in all 26.

## If a load does not appear in the game folder

The header shows the **resolved game folder**, in red if it does not exist, so
there is never any doubt about where saves are being written.

Loading now reads the file back afterwards and compares hashes. If the copy
succeeded but the bytes no longer match, something else is rewriting the slot —
in practice either The Quarry itself (quit to desktop, not just to the menu) or
a cloud sync client restoring the previous file. Steam Cloud is the usual
culprit: it will happily put its own copy back over yours moments after the
write. Disable cloud sync for The Quarry in its Steam properties while you are
swapping saves.

The **currently loaded** card also re-hashes the live slot whenever the window
regains focus, so it cannot show a stale entry after the game has written over
`SaveGame0.sav` in the background.

## Diagnostics

Set `QSM_LOG=1` before launching and the app appends to `%TEMP%\qsm2.log`
(catalog load, panel load, parse results). Off by default and near-free.

## Interface

The header carries the game logo and the wordmark, with the three actions
(**Save Current**, Import folder, Game folder) top-right rather than in a strip
along the bottom. Sort and filter sit directly above the list they control.

**Currently loaded** is a full-width card rendered like a tile — chapter art,
character portrait, colour bar and accent outline — rather than a plain text
banner, so the state you are in is recognisable at a glance.

**Sorting**: story order (default), newest first, character, act, note A–Z, or
play time. Act sorting compares the parsed number, so Act 2 precedes Act 10
rather than sorting as text. The choice persists.


- **Ctrl+scroll** anywhere resizes the whole interface (70–220%); **Ctrl+0**
  resets. The setting persists. Every measurement goes through one scale
  function, so fonts, rows, portraits and controls all grow together.
- **Selected** and **loaded** no longer collide: loaded keeps the blue outline
  and badge, selection outlines in the character's own colour, and every tile
  carries a character colour bar at its left edge.
- Context menus, scrollbars and dialogs are all custom-drawn. Native popup
  menus and `WS_VSCROLL` cannot be dark-themed, so both are replaced.
- Right-click a tile for load / rename / digest test / delete plus both folder
  shortcuts; right-click empty space for capture / import / folders.
- The note is renamed **in place** via the pencil beside it, rather than in a
  detached dialog. Enter commits, Escape cancels.

Three fixes worth recording, all found by driving the built binary rather than
reading the code:

- **Enter and Escape did nothing useful in the inline editor.** The main
  message loop runs `IsDialogMessageW`, which converts both into
  `WM_COMMAND IDOK` / `IDCANCEL` on the *main* window - so Enter committed
  nothing and Escape closed the application. The loop now skips
  `IsDialogMessage` (and the accelerator table) while the inline editor holds
  focus.
- **The inline editor painted white on dark.** It is a child of the panel, so
  the panel has to answer `WM_CTLCOLOREDIT`; only the main window did.
- **Context menus opened on the wrong monitor.** `SPI_GETWORKAREA` describes
  only the primary display. Clamping now uses `MonitorFromPoint` +
  `GetMonitorInfo` for the monitor under the cursor.

## Editing costumes and states

Each character's `CurrentCostumeVariant` is a JSON blob naming a `CostumeData`
asset. The panel lists every playable character and cycles
**Original → 1950s → 1980s**, mapping onto the shipped asset layout:

```
base : /Game/Characters/Models/<Char>/<Base>_CostumeData
50s  : /Game/Characters/DLC/Fifties/<Char>/<Base>_50s_CostumeData
80s  : /Game/Characters/DLC/Eighties/<Char>/<Base>_80s_CostumeData
```

The rewrite keeps the byte length identical: the JSON is re-emitted compactly
and padded with spaces, so the `FString` length, the `StrProperty` size and
every enclosing struct size are untouched — editing stays a `memcpy`, exactly
like the boolean and integer paths. The source JSON is pretty-printed with tabs
and CRLF, so there is ample slack. `modifiedAttributes` (injury, hair, shoes,
backpack, death state) is preserved verbatim, so a swap does not reset them.

### Outfit state and attributes

Beyond the DLC variant, each entry carries a `costumeString` and a list of
`modifiedAttributes`. Expanding a character exposes both:

- **Outfit state** — the alternate outfits the game actually uses for that
  character, e.g. Laura: Standard / Woods / WoodsNoEyepatch / Police /
  PoliceBandage / Return / dress; Emma: Standard / Overalls / underwear.
- **Attributes** — Hair State, Injury State, Blood State, shoes
  (LShoe_RShoe / Barefoot), backpack, eyepatch, StowedShotgun, DLC Jacket
  State, and the wet-shirt states.

The vocabularies are not guessed. They were harvested from the 42 reference
saves across the whole game and are offered per character, so an edit cannot
name a state the game has never produced for that character.

Costume variant, state and attribute edits all rebuild and reparse cleanly
across all 42 reference saves.

## Editing collectibles

The save records **only what was actually found** — there are no `false` rows
for undiscovered items, so the count in the panel header is the real one. That
makes un-collecting a one-byte flip but collecting an *insert*, which grows the
blob and requires every enclosing `Size` field to grow with it (see FORMAT.md).
Both directions work.

The **Collectibles** group lists tarot cards, clues, map locations and evidence
as a checklist with a `found / total` count. The list is the union of a
catalogue harvested from retail saves and whatever ids the open save actually
carries, so nothing is hidden just because the catalogue has not seen it.

Because a save cannot list what it never had, the catalogue covers what has
been observed rather than the game's full manifest — a card the reference saves
never collected is not offered. `PathChosenData` entries are branch bookkeeping
with opaque ids and stay hidden.

## Editing positions

`BlackboardDataBlob` turned out not to be opaque — it is a nested GVAS property
list wrapping a byte array of plain floats (see FORMAT.md). 12 bytes is an
`FVector`, 40 is an `FTransform`.

Every one lives in `NamedActorData`, one snapshot per actor, so walking that
array gives each position an owner. The **Positions** group lists the playable
characters with X / Y / Z steppers; a click moves 100 Unreal units (1 m), Shift
moves 1000. Doors, boxes and ambience emitters are filtered out.

Positions are stored per actor and repeated across sections, so an edit is
applied everywhere the same value appears.

## Editing relationships

The 50 directed relationship pairs each hold `{"currentAdjustment": N}`. The
**Relationships** group steps each by 5 (Shift: 25), clamped to ±100, written
with the same-length padding rule.

### What is still not editable

**Active character.** Checked directly this time rather than assumed: across 14
saves, no string variable in any blackboard matches `currentBaseCharacter`. The
candidates that mention Character or Player are camera bookmarks
(`ExplorationCamera_Camera_Player_Server`, which holds values like
`FollowCamSaveRestore`) and the per-character `CharacterVariation_*` slots,
which are empty. Control is held by the running gameflow state machines in
`StateMachineData` — 8 active machines per save — so who you play is a
consequence of which scripted sequence is live, not a field. Forcing the label
would rename the UI without moving control, and forcing the machine state needs
that format reversed first.

## Sound

Every cue is **synthesised at startup** — nothing is shipped as audio data. Each
is 16-bit mono PCM built from oscillator stacks, exponential envelopes and
low-passed noise, then handed to `waveOut`:

| cue | character |
|---|---|
| Click | filtered noise tick, ~70 ms |
| Toggle on / off | short blip bending up / down |
| Step | dry pip for `+`/`-` nudges |
| Open / Close | rising / falling sweep |
| Confirm | two notes a fifth apart |
| Load | rising C–E–G |
| Delete | low thud, pitch bending down |
| Error | flat minor second, deliberately sour |

The generator idiom (envelope × (oscillators + filtered noise), clamped to
int16) follows the wave synthesis in TheLastOfMe's `audio.cpp`. Noise uses a
seeded xorshift so a given build always sounds identical.

There is deliberately **no hover cue**. Pointer travel across a list changes
the hot row continuously, so any sound on that fires dozens of times a second
and stutters. Sound is attached to decisions, not to the pointer.

Levels are deliberately low — peaks around 0.2 full scale — because interface
sound that draws attention to itself becomes intolerable by the twentieth
click. Right-click empty space in the list to **mute**; the setting persists.
A machine with no output device simply stays silent: `waveOutOpen` failing is
not treated as an error.

Adds one import, `winmm`.

## Motion

The **currently loaded** banner slowly pans and zooms across its chapter art —
two oscillators on incommensurate periods (0.19 / 0.11 / 0.073 Hz) so the drift
never reads as a loop. Repainting is scoped to the banner rectangle on a 40 ms
timer, so it costs one small composite rather than a whole-window redraw.

The **selected row** in the list carries a glass pane — a glossy upper half
with a hard break at the midline, a specular streak that drifts across it, edge
hairlines and a corner vignette. It marks the current choice, and only that row
is repainted on the timer, so the rest of the list stays still.

The info panel carries a cast-poster background, one image per theme so
it sits correctly on a light or dark surface. It is half-desaturated and taken
down to roughly 5% opacity; at full colour it competes with the text over it.

## Music

`src/music.bin` is a pre-looped, pre-attenuated mono PCM buffer built by
`tools/make_music.py`. Decoding happens at build time, so the app carries no MP3
decoder: the buffer goes straight to `waveOut` with `WHDR_BEGINLOOP` /
`WHDR_ENDLOOP` and the driver repeats it with no streaming code at all.

The loop is made seamless by folding the tail onto the head with a 400 ms
equal-power crossfade. Whether that worked is measurable rather than a matter of
taste: compare the wrap discontinuity `|last - first|` against the median
adjacent-sample delta. Here the wrap is **0.00053 against a median step of
0.00113** — the seam is a smaller jump than an ordinary pair of neighbouring
samples, so it cannot click.

Volume is baked in at 1/10 rather than set through `waveOutSetVolume`, so it does
not depend on per-driver volume support. Right-click empty space to stop or
start it; the setting persists.

## Audio controls

A speaker toggle sits at the top right of the header and mutes **everything** —
one control rather than two, because separate music and effect mutes in the
header would be more surface than the feature deserves. Both are still
separately switchable from the right-click menu on empty list space. All of it
persists.

Music **pauses while the app is in the background** and resumes on focus.
Pausing is deliberately separate from muting, so returning to the window never
overrides a mute the user set: resume only starts playback if the user has not
muted it.

Turning music on by hand is treated as an override and switches the automatic
ducking off for good — having a deliberate choice undone by clicking away is
worse than the feature is worth. That override persists too.

## Launching the game

The green **Play** button opens `steam://rungameid/1577120`. The launch goes
through Steam rather than exec'ing the binary, because Steam has to be involved
for cloud saves, the overlay and playtime regardless, and the protocol handler
works wherever the game is installed. If the shell cannot open the link — no
Steam, or the protocol unregistered — the app says so instead of failing
silently.

The play triangle is drawn rather than typed: U+25B6 is missing from plenty of
UI fonts and renders as a box.

## Artwork

Chapter banners and character portraits are embedded in `src/assets.qpk`,
built by `tools/make_assets.py` from the raw art in `imgs/`. The pack holds
pre-scaled BGRA bitmaps, each zlib-deflated: because mz is already linked for
the save format, inflate is free and no image decoder is needed. 1.85 MB for
10 banners plus 9 portraits.

Compositing (cover-scale, darken, left scrim, alpha portrait) is done in
software into a 32bpp buffer and blitted through a rounded clip region, which
avoids pulling in `msimg32` for `AlphaBlend` and keeps per-pixel alpha correct.

The source portraits are fully opaque over a near-black backdrop, so drawn
straight onto chapter art they read as a hard black rectangle. `make_assets.py`
therefore bakes a soft edge into the alpha channel — a quadratic ramp across the
right 42% plus a short top/bottom fade — so the portrait dissolves into the
banner instead of sitting in a box.

`banners.png` is ten 413px stripes: row 0 is the epilogue, rows 1–9 are chapters
1–9. There is no prologue stripe and no chapter 10 stripe, so the prologue
borrows chapter 5 and `Act10*` falls back to chapter 9.

`emilie.png` is in the source art but matches no character id in the save
format, so it is not packed.

## Build

**MSVC** — open `QuarrySaveManager2.sln`, `Release|x64`, build. `/MT` static
CRT, so no VC++ redistributable. The `mz` core is C99 and marked `CompileAsC`.

**mingw-w64** — `./build_mingw.sh`.

## Dependencies

None beyond the Win32 API. Compression is `util::comp` + the `mz` core vendored
from GreedXplorer2 (`src/comp/`), which is exactly the `inflateZlib` /
`deflateZlib` pair this needs — the same code already used for Hyrule Warriors
GZ and Bullet Witch VFX2. Swapping in a newer GX2 `util/comp` is a
drop-in file replacement; the API is unchanged.

Imports: `kernel32`, `user32`, `gdi32`, `advapi32`, `shell32`, `ole32`,
`msvcrt`. `dwmapi` is loaded lazily. 440 KB stripped, x64, ASLR+DEP,
per-monitor-V2 DPI aware.

## Known-bug notes (fixed)

Three defects found by actually running the binary under Wine + Xvfb, not by
reading the code:

1. **Any dialog silently closed the app.** The modal procs called
   `PostQuitMessage` in `WM_DESTROY`. That is right for a main window and wrong
   for a nested loop: the `WM_QUIT` outlives the modal pump, sits in the queue,
   and the *outer* loop's `GetMessage` returns 0 on the next drain. The process
   then exits normally with code 0 — no crash, no exception, which is exactly
   what the debugger showed. Dialogs now never post a quit; `RunModal` re-tests
   `IsWindow(dlg)` after each dispatch (`DestroyWindow` runs synchronously
   inside `DispatchMessage`) and re-posts a *genuine* `WM_QUIT` if one arrives.

2. **Keyboard could not dismiss a confirm.** `IsDialogMessage` converts Enter
   and Escape into `WM_COMMAND IDOK`/`IDCANCEL`, so the `WM_KEYDOWN` handler
   never fired. Both routes are handled now.

3. **Escape did nothing while an edit control had focus** — the keystroke goes
   to the control, never to the dialog proc. Escape is intercepted in the pump
   instead, where focus is irrelevant.

Also fixed: `wsprintfW` is the USER32 formatter and has no `%lld`; it desynced
the varargs and the following `%s` dereferenced garbage (the `PaintTiles`
access violation). All formatting now uses the bounded CRT `swprintf`. And a
wedged previous instance no longer locks the app out — the single-instance
check requires the existing window to answer `WM_NULL` before deferring to it.

## Verification

Round-trip and edit correctness are checked against the 42-save reference set:

- **42/42 rebuild byte-identically** with no edits. This is the load-bearing
  test — it proves the writer models the container exactly, including the two
  gotchas in FORMAT.md (`compressedLen` counts 4 extra bytes; the trailer has
  two different shapes).
- **42/42 hash to unique blob ids**, so content addressing collapses real
  duplicates without false merges.
- Flipping every presentable story flag, rebuilding, and reparsing verifies
  6/6 flags changed and 0 mismatched, on both a mid-game and a completed save.
- Malformed input (empty, truncated header, truncated body, wrong magic,
  corrupt JSON, corrupt section table) returns a clean error rather than
  crashing; the section walker rolls back to its entry offset on any
  inconsistency instead of trusting a length field.

### UI, driven end to end under Wine + Xvfb

A driver process posts real commands to the running app and dismisses the
themed dialogs, then checks the app is still alive:

- Import → confirm accepted → **2 saves catalogued, options file skipped, app
  alive**; notes derived correctly (`SaveGame 01 Lara in prolong.sav` →
  `Lara in prolong`).
- Capture → prompt accepted → third entry added, app alive.
- Second import → **deduplicated** by content hash, still 3 blobs, app alive.
- Capture → Escape → dialog closes, nothing added, app alive.
- Select a tile → panel loads (`parseOk=1 vars=80 rewind=3`, 20 rows) → edit
  the rewind stepper → **Save as copy** → new entry persisted with
  `rewindLives: 13`, app alive.

The `WM_QUIT` regression has a dedicated test that builds the *old* code path
alongside the new one and asserts the difference: legacy reports
`leakedQuit=1 ticks=0`, fixed reports `leakedQuit=0 ticks=3`.

One known cosmetic effect: an edited save is larger than the original (~1.4 MB →
~1.5 MB). `mz` compresses a little less tightly than whatever the game shipped
with. Content is identical; only the deflate stream differs.
