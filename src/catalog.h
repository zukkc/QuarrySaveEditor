// ============================================================================
//  catalog.h - content-addressed save library.
//
//  Layout under the catalog root:
//     catalog.json          the database (notes + cached metadata)
//     blobs/<sha256>.sav    immutable save bytes, named by content hash
//
//  Content addressing means the note lives in the database, not the filename,
//  and capturing the same state twice collapses to one blob instead of two
//  near-identical multi-megabyte files.
// ============================================================================
#pragma once
#include <string>
#include <vector>
#include <cstdint>
#include "quarrysave.h"

namespace cat {

struct Entry {
    std::string  id;            // sha256 hex of the blob = its filename stem
    std::wstring note;          // "camp fire split"
    int64_t      added = 0;     // unix seconds, when captured
    uint64_t     size  = 0;

    // Cached so the list renders without touching a single blob.
    std::string  chapter, act, character, saveTime, digest;
    int64_t      playTime = 0, rewindLives = 0, lastSaveTime = 0;
    int          sections = 0;
    bool         edited = false;      // produced by the editor, digest stale
    std::string  derivedFrom;         // parent entry id when edited
    std::wstring origin;              // original filename if imported

    bool valid() const { return id.size() == 64; }
};

class Catalog {
public:
    // root is where catalog.json and blobs/ live.
    bool  Open(const std::wstring& root);
    bool  Save() const;

    const std::vector<Entry>& entries() const { return m_entries; }
    std::vector<Entry>&       entries()       { return m_entries; }

    const std::wstring& root() const { return m_root; }
    std::wstring blobPath(const std::string& id) const;

    // Store bytes as a blob and register them. If an identical blob already
    // exists the existing entry is returned and nothing is written.
    // Returns the entry id, or "" on failure.
    std::string Add(const std::vector<uint8_t>& bytes,
                    const std::wstring& note,
                    const quarry::SaveFile& parsed,
                    bool edited = false,
                    const std::string& derivedFrom = "",
                    const std::wstring& origin = L"");

    // Repoint an existing entry at new content, keeping its note and position.
    // Blobs are immutable, so this writes a new one and drops the old if
    // nothing else references it. Returns the new id, "" on failure.
    std::string ReplaceContent(const std::string& id,
                               const std::vector<uint8_t>& bytes,
                               const quarry::SaveFile& parsed,
                               bool markEdited);

    bool Remove(const std::string& id);          // drops entry + blob
    Entry* Find(const std::string& id);
    const Entry* Find(const std::string& id) const;

    bool SetNote(const std::string& id, const std::wstring& note);

private:
    std::wstring m_root;
    std::vector<Entry> m_entries;
};

// --- filesystem helpers shared with the UI ---------------------------------
bool DirExists(const std::wstring& p);
bool FileExists(const std::wstring& p);
bool EnsureDir(const std::wstring& p);
std::wstring JoinPath(const std::wstring& a, const std::wstring& b);
std::wstring DefaultGameSaveDir();
std::wstring DefaultCatalogRoot();

} // namespace cat
