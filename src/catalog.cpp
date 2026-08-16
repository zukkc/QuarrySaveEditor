#include "catalog.h"
#include "minijson.h"
#ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shlobj.h>
#include <cstdio>
#include <ctime>

namespace cat {

using quarry::Widen;
using quarry::Narrow;

// ---------------------------------------------------------------------------
bool DirExists(const std::wstring& p)
{
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

bool FileExists(const std::wstring& p)
{
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

std::wstring JoinPath(const std::wstring& a, const std::wstring& b)
{
    if (a.empty()) return b;
    std::wstring o = a;
    if (o.back() != L'\\' && o.back() != L'/') o += L'\\';
    return o + b;
}

// Creates intermediate directories as needed.
bool EnsureDir(const std::wstring& p)
{
    if (p.empty() || DirExists(p)) return true;
    size_t slash = p.find_last_of(L"\\/");
    if (slash != std::wstring::npos && slash > 2)
        EnsureDir(p.substr(0, slash));
    if (CreateDirectoryW(p.c_str(), nullptr)) return true;
    return GetLastError() == ERROR_ALREADY_EXISTS;
}

// CSIDL rather than FOLDERID_*: MinGW's import libs don't export the
// KNOWNFOLDERID GUIDs, and SHGetFolderPathW covers every supported target.
static std::wstring LocalAppData()
{
    wchar_t buf[MAX_PATH] = {0};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr,
                                   SHGFP_TYPE_CURRENT, buf)) && buf[0])
        return buf;
    wchar_t env[MAX_PATH * 2] = {0};
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", env, MAX_PATH * 2) && env[0])
        return env;
    return L"";
}

std::wstring DefaultGameSaveDir()
{
    std::wstring l = LocalAppData();
    if (l.empty()) return L"";
    return JoinPath(JoinPath(l, L"TheQuarry\\Saved"), L"SaveGames");
}

std::wstring DefaultCatalogRoot()
{
    std::wstring l = LocalAppData();
    if (l.empty()) return L"";
    return JoinPath(l, L"QuarrySaveManager\\Catalog");
}

// ---------------------------------------------------------------------------
//  JSON writing (small enough not to justify a library)
// ---------------------------------------------------------------------------
namespace {

void EscapeTo(std::string& out, const std::string& s)
{
    for (unsigned char c : s) {
        switch (c) {
        case '"':  out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n";  break;
        case '\r': out += "\\r";  break;
        case '\t': out += "\\t";  break;
        default:
            if (c < 0x20) { char b[8]; snprintf(b, sizeof(b), "\\u%04x", c); out += b; }
            else out += (char)c;
        }
    }
}

void KV(std::string& o, const char* k, const std::string& v, bool comma = true)
{
    o += "\""; o += k; o += "\":\"";
    EscapeTo(o, v);
    o += comma ? "\"," : "\"";
}

void KVn(std::string& o, const char* k, long long v, bool comma = true)
{
    char b[32]; snprintf(b, sizeof(b), "%lld", v);
    o += "\""; o += k; o += "\":"; o += b; if (comma) o += ",";
}

void KVb(std::string& o, const char* k, bool v, bool comma = true)
{
    o += "\""; o += k; o += "\":"; o += v ? "true" : "false"; if (comma) o += ",";
}

} // namespace

// ---------------------------------------------------------------------------
std::wstring Catalog::blobPath(const std::string& id) const
{
    return JoinPath(JoinPath(m_root, L"blobs"), Widen(id) + L".sav");
}

bool Catalog::Open(const std::wstring& root)
{
    m_root = root;
    m_entries.clear();
    if (!EnsureDir(m_root)) return false;
    EnsureDir(JoinPath(m_root, L"blobs"));

    std::wstring db = JoinPath(m_root, L"catalog.json");
    std::vector<uint8_t> buf;
    if (!quarry::ReadWholeFile(db, buf)) return true;    // fresh catalog

    mj::Value root_;
    if (!mj::Parser::Parse((const char*)buf.data(), buf.size(), root_)) return true;
    const mj::Value* arr = root_.find("entries");
    if (!arr || arr->type != mj::Type::Arr) return true;

    for (const mj::Value& e : arr->arr) {
        if (e.type != mj::Type::Obj) continue;
        Entry en;
        en.id           = e.getStr("id");
        en.note         = Widen(e.getStr("note"));
        en.added        = e.getInt("added");
        en.size         = (uint64_t)e.getInt("size");
        en.chapter      = e.getStr("chapter");
        en.act          = e.getStr("act");
        en.character    = e.getStr("character");
        en.saveTime     = e.getStr("saveTime");
        en.digest       = e.getStr("digest");
        en.playTime     = e.getInt("playTime");
        en.rewindLives  = e.getInt("rewindLives");
        en.lastSaveTime = e.getInt("lastSaveTime");
        en.sections     = (int)e.getInt("sections");
        en.edited       = e.getBool("edited");
        en.derivedFrom  = e.getStr("derivedFrom");
        en.origin       = Widen(e.getStr("origin"));
        if (!en.valid()) continue;
        // Drop rows whose blob has gone missing, so the list never lies.
        if (!FileExists(blobPath(en.id))) continue;
        m_entries.push_back(std::move(en));
    }
    return true;
}

bool Catalog::Save() const
{
    std::string o;
    o.reserve(4096 + m_entries.size() * 320);
    o += "{\n  \"version\": 1,\n  \"entries\": [\n";
    for (size_t i = 0; i < m_entries.size(); ++i) {
        const Entry& e = m_entries[i];
        o += "    {";
        KV (o, "id",           e.id);
        KV (o, "note",         Narrow(e.note));
        KVn(o, "added",        e.added);
        KVn(o, "size",         (long long)e.size);
        KV (o, "chapter",      e.chapter);
        KV (o, "act",          e.act);
        KV (o, "character",    e.character);
        KV (o, "saveTime",     e.saveTime);
        KV (o, "digest",       e.digest);
        KVn(o, "playTime",     e.playTime);
        KVn(o, "rewindLives",  e.rewindLives);
        KVn(o, "lastSaveTime", e.lastSaveTime);
        KVn(o, "sections",     e.sections);
        KVb(o, "edited",       e.edited);
        KV (o, "derivedFrom",  e.derivedFrom);
        KV (o, "origin",       Narrow(e.origin), false);
        o += "}";
        if (i + 1 < m_entries.size()) o += ",";
        o += "\n";
    }
    o += "  ]\n}\n";

    // Write to a temp file then swap, so a crash mid-write can't destroy the
    // database.
    std::wstring db  = JoinPath(m_root, L"catalog.json");
    std::wstring tmp = db + L".tmp";
    if (!quarry::WriteWholeFile(tmp, (const uint8_t*)o.data(), o.size())) return false;
    if (!MoveFileExW(tmp.c_str(), db.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
}

Entry* Catalog::Find(const std::string& id)
{
    for (Entry& e : m_entries) if (e.id == id) return &e;
    return nullptr;
}

const Entry* Catalog::Find(const std::string& id) const
{
    for (const Entry& e : m_entries) if (e.id == id) return &e;
    return nullptr;
}

std::string Catalog::Add(const std::vector<uint8_t>& bytes,
                         const std::wstring& note,
                         const quarry::SaveFile& p,
                         bool edited,
                         const std::string& derivedFrom,
                         const std::wstring& origin)
{
    if (bytes.empty()) return "";
    std::string id = quarry::Sha256Hex(bytes.data(), bytes.size());

    if (Entry* ex = Find(id)) {
        // Identical content already catalogued; just let the note win if the
        // caller supplied a better one.
        if (!note.empty()) ex->note = note;
        Save();
        return id;
    }

    std::wstring bp = blobPath(id);
    if (!FileExists(bp)) {
        if (!EnsureDir(JoinPath(m_root, L"blobs"))) return "";
        if (!quarry::WriteWholeFile(bp, bytes.data(), bytes.size())) return "";
    }

    Entry e;
    e.id           = id;
    e.note         = note;
    e.added        = (int64_t)time(nullptr);
    e.size         = bytes.size();
    e.chapter      = p.currentChapter;
    e.act          = p.currentActName;
    e.character    = p.currentBaseCharacter;
    e.saveTime     = p.lastSaveTimeString;
    e.digest       = p.digest;
    e.playTime     = p.totalPlayTime;
    e.rewindLives  = p.rewindLives;
    e.lastSaveTime = p.lastSaveTime;
    e.sections     = (int)p.sections.size();
    e.edited       = edited;
    e.derivedFrom  = derivedFrom;
    e.origin       = origin;
    m_entries.push_back(std::move(e));
    Save();
    return id;
}

std::string Catalog::ReplaceContent(const std::string& id,
                                    const std::vector<uint8_t>& bytes,
                                    const quarry::SaveFile& p,
                                    bool markEdited)
{
    Entry* e = Find(id);
    if (!e || bytes.empty()) return "";

    std::string nid = quarry::Sha256Hex(bytes.data(), bytes.size());
    if (nid == id) return id;                    // content unchanged

    std::wstring bp = blobPath(nid);
    if (!FileExists(bp)) {
        if (!EnsureDir(JoinPath(m_root, L"blobs"))) return "";
        if (!quarry::WriteWholeFile(bp, bytes.data(), bytes.size())) return "";
    }

    std::string old = e->id;
    e->id           = nid;
    e->size         = bytes.size();
    e->chapter      = p.currentChapter;
    e->act          = p.currentActName;
    e->character    = p.currentBaseCharacter;
    e->saveTime     = p.lastSaveTimeString;
    e->digest       = p.digest;
    e->playTime     = p.totalPlayTime;
    e->rewindLives  = p.rewindLives;
    e->lastSaveTime = p.lastSaveTime;
    e->sections     = (int)p.sections.size();
    if (markEdited) e->edited = true;

    bool referenced = false;
    for (const Entry& x : m_entries) if (x.id == old) { referenced = true; break; }
    if (!referenced) DeleteFileW(blobPath(old).c_str());

    Save();
    return nid;
}

bool Catalog::Remove(const std::string& id)
{
    for (size_t i = 0; i < m_entries.size(); ++i) {
        if (m_entries[i].id != id) continue;
        std::wstring bp = blobPath(id);
        m_entries.erase(m_entries.begin() + i);
        // Blobs are content-addressed, so only unlink once nothing references it.
        bool referenced = false;
        for (const Entry& e : m_entries) if (e.id == id) { referenced = true; break; }
        if (!referenced) DeleteFileW(bp.c_str());
        Save();
        return true;
    }
    return false;
}

bool Catalog::SetNote(const std::string& id, const std::wstring& note)
{
    if (Entry* e = Find(id)) { e->note = note; Save(); return true; }
    return false;
}

} // namespace cat
