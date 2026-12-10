#include "quarrysave.h"
#include "minijson.h"
#include "comp/deflate.h"
#include <cstring>
#include <cstdio>
#include <cctype>
#include <algorithm>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <wincrypt.h>
#else
#  include <cstdlib>
#endif

namespace quarry {

// ---------------------------------------------------------------------------
//  Bounds-checked cursor. Every read validates, so a truncated or hostile file
//  exits through an error rather than reading past the buffer.
// ---------------------------------------------------------------------------
namespace {

struct Cur {
    const uint8_t* p; size_t n, o; bool bad;
    Cur(const uint8_t* d, size_t len, size_t off = 0) : p(d), n(len), o(off), bad(false) {}
    bool need(size_t k) const { return !bad && o + k <= n; }
    uint8_t  u8()  { if (!need(1)) { bad = true; return 0; } return p[o++]; }
    uint16_t u16() { if (!need(2)) { bad = true; return 0; } uint16_t v; memcpy(&v,p+o,2); o+=2; return v; }
    uint32_t u32() { if (!need(4)) { bad = true; return 0; } uint32_t v; memcpy(&v,p+o,4); o+=4; return v; }
    int32_t  i32() { return (int32_t)u32(); }
    int64_t  i64() { if (!need(8)) { bad = true; return 0; } int64_t v; memcpy(&v,p+o,8); o+=8; return v; }
    float    f32() { if (!need(4)) { bad = true; return 0.f; } float v; memcpy(&v,p+o,4); o+=4; return v; }
    void     skipGuid() { if (!need(16)) { bad = true; return; } o += 16; }
    // UE4 FString: i32 length including NUL. Negative = UTF-16LE.
    std::string fstr() {
        int32_t len = i32();
        if (bad) return "";
        if (len == 0) return "";
        if (len < 0) {
            int64_t cnt = -(int64_t)len;
            if (cnt > 65536 || !need((size_t)cnt * 2)) { bad = true; return ""; }
            std::string s; s.reserve((size_t)cnt);
            for (int64_t i = 0; i < cnt - 1; ++i) {           // drop NUL
                uint16_t w; memcpy(&w, p + o + i * 2, 2);
                s.push_back(w < 128 ? (char)w : '?');
            }
            o += (size_t)cnt * 2;
            return s;
        }
        if (len > 1 << 20 || !need((size_t)len)) { bad = true; return ""; }
        std::string s((const char*)p + o, (size_t)len - 1);
        o += (size_t)len;
        return s;
    }
};

bool IsHex32(const uint8_t* p) {
    for (int i = 0; i < 32; ++i) {
        uint8_t c = p[i];
        if (!((c>='0'&&c<='9')||(c>='a'&&c<='f')||(c>='A'&&c<='F'))) return false;
    }
    return true;
}

void PutU32(std::vector<uint8_t>& v, uint32_t x) {
    v.insert(v.end(), (uint8_t*)&x, (uint8_t*)&x + 4);
}
void PutI64(std::vector<uint8_t>& v, int64_t x) {
    v.insert(v.end(), (uint8_t*)&x, (uint8_t*)&x + 8);
}
void PutFStr(std::vector<uint8_t>& v, const std::string& s) {
    PutU32(v, (uint32_t)(s.size() + 1));
    v.insert(v.end(), s.begin(), s.end());
    v.push_back(0);
}

} // namespace

// ---------------------------------------------------------------------------
//  SHA-256 (content addressing for the catalog)
// ---------------------------------------------------------------------------
namespace {
struct Sha256 {
    uint32_t h[8]; uint64_t len; uint8_t buf[64]; size_t bl;
    Sha256() { reset(); }
    void reset() {
        static const uint32_t iv[8] = {0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,
                                       0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
        memcpy(h, iv, sizeof(h)); len = 0; bl = 0;
    }
    static uint32_t ror(uint32_t x, int c) { return (x >> c) | (x << (32 - c)); }
    void block(const uint8_t* p) {
        static const uint32_t k[64] = {
        0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
        0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
        0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
        0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
        0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
        0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
        0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
        0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};
        uint32_t w[64];
        for (int i = 0; i < 16; ++i)
            w[i] = (p[i*4]<<24)|(p[i*4+1]<<16)|(p[i*4+2]<<8)|p[i*4+3];
        for (int i = 16; i < 64; ++i) {
            uint32_t s0 = ror(w[i-15],7)^ror(w[i-15],18)^(w[i-15]>>3);
            uint32_t s1 = ror(w[i-2],17)^ror(w[i-2],19)^(w[i-2]>>10);
            w[i] = w[i-16] + s0 + w[i-7] + s1;
        }
        uint32_t a=h[0],b=h[1],c=h[2],d=h[3],e=h[4],f=h[5],g=h[6],hh=h[7];
        for (int i = 0; i < 64; ++i) {
            uint32_t S1 = ror(e,6)^ror(e,11)^ror(e,25);
            uint32_t ch = (e&f)^((~e)&g);
            uint32_t t1 = hh + S1 + ch + k[i] + w[i];
            uint32_t S0 = ror(a,2)^ror(a,13)^ror(a,22);
            uint32_t mj = (a&b)^(a&c)^(b&c);
            uint32_t t2 = S0 + mj;
            hh=g; g=f; f=e; e=d+t1; d=c; c=b; b=a; a=t1+t2;
        }
        h[0]+=a;h[1]+=b;h[2]+=c;h[3]+=d;h[4]+=e;h[5]+=f;h[6]+=g;h[7]+=hh;
    }
    void update(const uint8_t* p, size_t n) {
        len += n;
        while (n) {
            size_t take = 64 - bl; if (take > n) take = n;
            memcpy(buf + bl, p, take); bl += take; p += take; n -= take;
            if (bl == 64) { block(buf); bl = 0; }
        }
    }
    std::string hex() {
        uint64_t bits = len * 8;
        uint8_t pad = 0x80; update(&pad, 1);
        uint8_t z = 0;
        while (bl != 56) update(&z, 1);
        uint8_t be[8];
        for (int i = 0; i < 8; ++i) be[i] = (uint8_t)(bits >> (56 - i * 8));
        update(be, 8);
        char out[65];
        for (int i = 0; i < 8; ++i)
            snprintf(out + i * 8, 9, "%08x", h[i]);
        return std::string(out, 64);
    }
};
} // namespace

std::string Sha256Hex(const uint8_t* d, size_t n)
{
    Sha256 s; s.update(d, n); return s.hex();
}

// ---------------------------------------------------------------------------
//  Parsing
// ---------------------------------------------------------------------------
ParseResult ParseBuffer(const uint8_t* d, size_t len, SaveFile& out)
{
    if (len < 16) return out.result = ParseResult::TooSmall;
    out.fileSize = len;

    Cur c(d, len);
    uint32_t magic = c.u32();
    if (magic == kMagicGVAS) return out.result = ParseResult::IsOptionsFile;
    if (magic != kMagic)     return out.result = ParseResult::WrongMagic;

    out.version = c.u32();
    uint32_t jl = c.u32();
    if (!c.need(jl) || jl == 0) return out.result = ParseResult::TruncatedBody;

    out.jsonRaw.assign((const char*)d + c.o, jl);
    {
        size_t n = jl;
        while (n && out.jsonRaw[n-1] == '\0') --n;
        mj::Value root;
        if (!mj::Parser::Parse(out.jsonRaw.data(), n, root) || root.type != mj::Type::Obj)
            return out.result = ParseResult::BadJson;

        out.saveId               = root.getStr("saveId");
        out.slotName             = root.getStr("slotName");
        out.lastSaveTimeString   = root.getStr("lastSaveTimeString");
        out.saveGameType         = root.getStr("saveGameType");
        out.lastSaveTime         = root.getInt("lastSaveTime");
        out.totalPlayTime        = root.getInt("totalPlayTime");
        out.gameCompleteTime     = root.getInt("gameCompleteTime");
        out.gameflowVersion      = root.getInt("gameflowVersion");
        out.currentChapter       = root.getStr("currentChapter");
        out.currentBaseCharacter = root.getStr("currentBaseCharacter");
        out.currentActName       = root.getStr("currentActName");
        out.currentWolfPackMode  = root.getStr("currentWolfPackMode");
        out.rewindLives          = root.getInt("rewindLives");
        out.highestChunkIndex    = root.getInt("highestChunkIndexReferenced");
        out.telemetrySent        = root.getBool("bTelemetrySent");
        out.deadCharacters       = root.getStrArray("deadCharacters");

        if (const mj::Value* h = root.find("history")) {
            if (h->type == mj::Type::Arr) {
                for (const mj::Value& e : h->arr) {
                    if (e.type != mj::Type::Obj) continue;
                    HistoryEntry he;
                    std::string cv = e.getStr("c");
                    size_t bar = cv.find('|');
                    if (bar == std::string::npos) he.chapter = cv;
                    else { he.chapter = cv.substr(0, bar); he.act = cv.substr(bar + 1); }
                    he.records = e.getStrArray("r");
                    if (!he.chapter.empty()) ++out.chaptersVisited;
                    out.recordCount += (int)he.records.size();
                    out.history.push_back(std::move(he));
                }
            }
        }
    }
    c.o += jl;

    // --- sections ---
    while (!c.bad && c.o + 36 < len) {
        size_t mark = c.o;
        if (c.o + 36 == len) break;

        Section s;
        s.index   = c.u32();
        s.mapName = c.fstr();
        s.actName = c.fstr();
        if (c.bad) { c.o = mark; break; }
        c.u32();                       // compressedLen (derivable)
        c.u32();                       // uncompressedLen (mirrors totalUncompressed)

        size_t compStart = c.o;        // chunk table begins right after the 4 i64s
        int64_t tag = c.i64(), blk = c.i64();
        int64_t totC = c.i64(), totU = c.i64();
        if (c.bad || tag != kPkgTag || blk <= 0 || totU < 0) { c.o = mark; break; }

        int64_t nch = (totU + blk - 1) / blk;
        if (nch < 0 || nch > 65536) { c.o = mark; break; }

        int64_t sum = 0;
        s.chunkComp.reserve((size_t)nch); s.chunkUncomp.reserve((size_t)nch);
        for (int64_t i = 0; i < nch; ++i) {
            int64_t a = c.i64(), b = c.i64();
            if (c.bad || a < 0) break;
            s.chunkComp.push_back(a); s.chunkUncomp.push_back(b);
            sum += a;
        }
        if (c.bad || sum != totC) { c.o = mark; break; }
        if (!c.need((size_t)sum))  { c.o = mark; break; }
        c.o += (size_t)sum;

        s.totalUncompressed = totU;
        s.rawCompressed.assign(d + compStart, d + c.o);   // header + table + payload
        out.sections.push_back(std::move(s));
    }

    // Whatever remains is the trailer; keep it byte-for-byte.
    if (c.o <= len) out.trailer.assign(d + c.o, d + len);

    if (len >= 32 && IsHex32(d + len - 32)) {
        out.digestPresent = true;
        out.digest.assign((const char*)d + len - 32, 32);
    }
    return out.result = ParseResult::Ok;
}

// ---------------------------------------------------------------------------
bool ReadWholeFile(const std::wstring& path, std::vector<uint8_t>& out)
{
#ifdef _WIN32
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{}; GetFileSizeEx(h, &sz);
    if (sz.QuadPart <= 0 || sz.QuadPart > (64ll << 20)) { CloseHandle(h); return false; }
    out.resize((size_t)sz.QuadPart);
    DWORD got = 0;
    BOOL ok = ReadFile(h, out.data(), (DWORD)out.size(), &got, nullptr);
    CloseHandle(h);
    return ok && got == out.size();
#else
    FILE* f = fopen(Narrow(path).c_str(), "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    if (n <= 0) { fclose(f); return false; }
    out.resize((size_t)n);
    size_t got = fread(out.data(), 1, out.size(), f);
    fclose(f);
    return got == out.size();
#endif
}

bool WriteWholeFile(const std::wstring& path, const uint8_t* d, size_t n)
{
#ifdef _WIN32
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD put = 0;
    BOOL ok = WriteFile(h, d, (DWORD)n, &put, nullptr);
    CloseHandle(h);
    return ok && put == n;
#else
    FILE* f = fopen(Narrow(path).c_str(), "wb");
    if (!f) return false;
    size_t put = fwrite(d, 1, n, f);
    fclose(f);
    return put == n;
#endif
}

ParseResult ParseFile(const std::wstring& path, SaveFile& out)
{
    std::vector<uint8_t> buf;
    if (!ReadWholeFile(path, buf)) return out.result = ParseResult::FileNotFound;
    return ParseBuffer(buf.data(), buf.size(), out);
}

// ---------------------------------------------------------------------------
//  Inflate / deflate a section
// ---------------------------------------------------------------------------
bool InflateSection(Section& s)
{
    if (s.inflatedValid) return true;
    // rawCompressed = 4 i64 header + chunk table + payload
    size_t tableBytes = s.chunkComp.size() * 16;
    size_t off = 32 + tableBytes;
    if (off > s.rawCompressed.size()) return false;

    s.inflated.clear();
    s.inflated.reserve((size_t)s.totalUncompressed);
    for (size_t i = 0; i < s.chunkComp.size(); ++i) {
        size_t cs = (size_t)s.chunkComp[i];
        if (off + cs > s.rawCompressed.size()) return false;
        std::vector<uint8_t> part;
        if (!util::comp::inflateZlib(s.rawCompressed.data() + off, cs, part,
                                     (size_t)s.chunkUncomp[i]))
            return false;
        s.inflated.insert(s.inflated.end(), part.begin(), part.end());
        off += cs;
    }
    if ((int64_t)s.inflated.size() != s.totalUncompressed) return false;
    s.inflatedValid = true;
    return true;
}

void DropInflated(Section& s)
{
    if (s.dirty) return;                 // still needed for the rebuild
    s.inflated.clear();
    s.inflated.shrink_to_fit();
    s.inflatedValid = false;
}

namespace {
// Recompress an edited section back into the game's chunked layout.
bool RecompressSection(const Section& s, std::vector<uint8_t>& out)
{
    const int64_t blk = kBlockSize;
    size_t total = s.inflated.size();
    size_t nch = (total + (size_t)blk - 1) / (size_t)blk;

    std::vector<std::vector<uint8_t>> parts;
    parts.reserve(nch);
    int64_t totC = 0;
    for (size_t i = 0; i < nch; ++i) {
        size_t off = i * (size_t)blk;
        size_t len = (std::min)((size_t)blk, total - off);
        std::vector<uint8_t> z;
        if (!util::comp::deflateZlib(s.inflated.data() + off, len, z)) return false;
        totC += (int64_t)z.size();
        parts.push_back(std::move(z));
    }

    out.clear();
    PutI64(out, kPkgTag);
    PutI64(out, blk);
    PutI64(out, totC);
    PutI64(out, (int64_t)total);
    for (size_t i = 0; i < nch; ++i) {
        size_t off = i * (size_t)blk;
        size_t len = (std::min)((size_t)blk, total - off);
        PutI64(out, (int64_t)parts[i].size());
        PutI64(out, (int64_t)len);
    }
    for (auto& p : parts) out.insert(out.end(), p.begin(), p.end());
    return true;
}
} // namespace

// ---------------------------------------------------------------------------
//  GVAS property walk
// ---------------------------------------------------------------------------
namespace {

PropKind KindOf(const std::string& t)
{
    if (t == "BoolProperty")   return PropKind::Bool;
    if (t == "IntProperty")    return PropKind::Int;
    if (t == "FloatProperty")  return PropKind::Float;
    if (t == "StrProperty")    return PropKind::Str;
    if (t == "NameProperty")   return PropKind::Name;
    if (t == "StructProperty") return PropKind::Struct;
    if (t == "ArrayProperty" || t == "SetProperty") return PropKind::Array;
    if (t == "EnumProperty" || t == "ByteProperty") return PropKind::Enum;
    if (t == "ObjectProperty") return PropKind::Object;
    return PropKind::Unknown;
}

// Skip the GVAS file header, leaving the cursor on the first property tag.
bool ReadGvasHeader(Cur& c)
{
    if (!c.need(4) || memcmp(c.p + c.o, "GVAS", 4) != 0) return false;
    c.o += 4;
    c.u32();               // SaveGameFileVersion
    c.u32();               // PackageFileUE4Version
    c.u16(); c.u16(); c.u16(); c.u32();   // FEngineVersion
    c.fstr();              // branch
    c.i32();               // CustomVersionFormat
    int32_t n = c.i32();
    if (c.bad || n < 0 || n > 4096) return false;
    if (!c.need((size_t)n * 20)) return false;
    c.o += (size_t)n * 20; // FGuid + int32 per entry
    c.fstr();              // SaveGameClassName
    return !c.bad;
}

// One run of FPropertyTag + value, terminated by the "None" name.
// NOTE: Size and ArrayIndex are int32 each - reading one int64 misaligns
// everything from the first HasPropertyGuid byte onward.
bool ReadProps(Cur& c, size_t end, std::vector<PropRef>& out)
{
    out.clear();
    while (!c.bad && c.o < end) {
        PropRef p;
        p.name = c.fstr();
        if (c.bad || p.name.empty() || p.name == "None") break;
        p.type = c.fstr();
        if (c.bad) break;
        p.kind = KindOf(p.type);
        p.sizeAt = c.o;
        p.size = c.i32();
        c.i32();                       // ArrayIndex
        if (c.bad || p.size < 0) break;

        if (p.kind == PropKind::Struct) { p.structName = c.fstr(); c.skipGuid(); }
        else if (p.kind == PropKind::Bool) { p.tagAt = c.o; c.u8(); }
        else if (p.kind == PropKind::Enum) { c.fstr(); }
        else if (p.kind == PropKind::Array) { p.innerType = c.fstr(); }
        else if (p.type == "MapProperty") { c.fstr(); c.fstr(); }
        c.u8();                        // HasPropertyGuid
        if (c.bad) break;

        p.valueAt = c.o;
        size_t adv = (p.kind == PropKind::Bool) ? 0 : (size_t)p.size;
        if (c.o + adv > end) break;
        c.o += adv;
        out.push_back(std::move(p));
    }
    return true;
}

const PropRef* Find(const std::vector<PropRef>& v, const char* n)
{
    for (const PropRef& p : v) if (p.name == n) return &p;
    return nullptr;
}

// Header of an ArrayProperty(StructProperty): count + one inner tag.
// Leaves the cursor on the first element body.
bool ArrayOfStructHeader(Cur& c, int32_t& count)
{
    count = c.i32();
    if (c.bad || count < 0 || count > 1000000) return false;
    if (count == 0) return true;
    c.fstr(); c.fstr();        // inner Name, Type
    c.i32();  c.i32();         // inner Size, ArrayIndex
    c.fstr(); c.skipGuid(); c.u8();
    return !c.bad;
}

struct BB { std::string name; size_t at; int32_t size; };

// GVAS -> Data -> GFSaveGameData -> NamedGlobalBlackboardSnapshots
bool GetBlackboards(const std::vector<uint8_t>& blob, std::vector<BB>& out)
{
    out.clear();
    Cur c(blob.data(), blob.size());
    if (!ReadGvasHeader(c)) return false;

    std::vector<PropRef> top;
    ReadProps(c, blob.size(), top);
    if (top.empty()) return false;
    const PropRef& data = top[0];

    Cur c2(blob.data(), blob.size(), data.valueAt);
    std::vector<PropRef> common;
    ReadProps(c2, data.valueAt + data.size, common);
    const PropRef* gf = Find(common, "GFSaveGameData");
    if (!gf) return false;

    Cur c3(blob.data(), blob.size(), gf->valueAt);
    std::vector<PropRef> sub;
    ReadProps(c3, gf->valueAt + gf->size, sub);
    const PropRef* ng = Find(sub, "NamedGlobalBlackboardSnapshots");
    if (!ng) return false;

    Cur c4(blob.data(), blob.size(), ng->valueAt);
    int32_t cnt = 0;
    if (!ArrayOfStructHeader(c4, cnt)) return false;
    size_t end = ng->valueAt + ng->size;

    for (int32_t i = 0; i < cnt && !c4.bad; ++i) {
        std::vector<PropRef> ps;
        ReadProps(c4, end, ps);
        if (ps.empty()) break;
        const PropRef* nm = Find(ps, "BlackboardName");
        const PropRef* sn = Find(ps, "Snapshot");
        if (!nm || !sn) continue;
        Cur cn(blob.data(), blob.size(), nm->valueAt);
        BB b; b.name = cn.fstr(); b.at = sn->valueAt; b.size = sn->size;
        out.push_back(std::move(b));
    }
    return true;
}

struct FoundVar { std::string name; PropKind kind; size_t off; bool b; int32_t i; float f; };

// Walk one blackboard's NameValuePairs / VarRefValuePairs buckets, collecting
// fixed-width values we can patch in place.
void ScanBlackboard(const std::vector<uint8_t>& blob, const BB& bb,
                    std::vector<FoundVar>& out)
{
    Cur c(blob.data(), blob.size(), bb.at);
    std::vector<PropRef> groups;
    ReadProps(c, bb.at + bb.size, groups);

    for (const PropRef& grp : groups) {
        Cur cg(blob.data(), blob.size(), grp.valueAt);
        std::vector<PropRef> cats;
        ReadProps(cg, grp.valueAt + grp.size, cats);

        for (const PropRef& cat : cats) {
            if (cat.kind != PropKind::Array) continue;
            Cur ca(blob.data(), blob.size(), cat.valueAt);
            int32_t n = 0;
            if (!ArrayOfStructHeader(ca, n) || n == 0) continue;
            size_t end = cat.valueAt + cat.size;

            for (int32_t i = 0; i < n && !ca.bad; ++i) {
                std::vector<PropRef> ps;
                ReadProps(ca, end, ps);
                if (ps.empty()) break;

                std::string key;
                const PropRef* val = nullptr;
                for (const PropRef& p : ps) {
                    if (p.name == "Name") {
                        Cur ck(blob.data(), blob.size(), p.valueAt);
                        key = ck.fstr();
                    } else if (p.name == "VariableReference") {
                        Cur ci(blob.data(), blob.size(), p.valueAt);
                        std::vector<PropRef> inner;
                        ReadProps(ci, p.valueAt + p.size, inner);
                        if (!inner.empty()) {
                            Cur co(blob.data(), blob.size(), inner[0].valueAt);
                            key = co.fstr();
                        }
                    } else if (p.name == "Value") {
                        val = &p;
                    }
                }
                if (key.empty() || !val) continue;

                size_t colon = key.rfind(':');
                if (colon != std::string::npos) key = key.substr(colon + 1);
                // Anonymous designer variables carry no meaning to a user.
                if (key.compare(0, 22, "GFBlackboardVariable_0") == 0) continue;
                if (key.find("GFBlackboardVariable") == 0) continue;

                FoundVar fv; fv.name = key; fv.off = 0;
                fv.b = false; fv.i = 0; fv.f = 0.f;
                if (val->kind == PropKind::Bool) {
                    fv.kind = PropKind::Bool; fv.off = val->tagAt;
                    fv.b = blob[val->tagAt] != 0;
                } else if (val->kind == PropKind::Int && val->size == 4) {
                    fv.kind = PropKind::Int; fv.off = val->valueAt;
                    memcpy(&fv.i, blob.data() + val->valueAt, 4);
                } else if (val->kind == PropKind::Float && val->size == 4) {
                    fv.kind = PropKind::Float; fv.off = val->valueAt;
                    memcpy(&fv.f, blob.data() + val->valueAt, 4);
                } else continue;
                out.push_back(std::move(fv));
            }
        }
    }
}

// Blackboards worth exposing. The per-chapter *_variables sets are thousands of
// designer flags with no readable meaning; surfacing them would be noise.
bool InterestingBB(const std::string& n)
{
    return n == "GameState" || n == "Relationships" ||
           n == "RunthroughCollectables" || n == "TarotVisitedStatus" ||
           n == "WolfPack" || n == "GameStatsSaveGame";
}

} // namespace

bool GetBlackboardRanges(const std::vector<uint8_t>& blob, std::vector<BBRange>& out)
{
    out.clear();
    std::vector<BB> bbs;
    if (!GetBlackboards(blob, bbs)) return false;
    for (const BB& b : bbs)
        out.push_back(BBRange{ b.name, b.at, b.at + (size_t)b.size });
    return !out.empty();
}

bool GetActorRanges(const std::vector<uint8_t>& blob, std::vector<BBRange>& out)
{
    out.clear();
    Cur c(blob.data(), blob.size());
    if (!ReadGvasHeader(c)) return false;
    std::vector<PropRef> top;
    ReadProps(c, blob.size(), top);
    if (top.empty()) return false;

    Cur c2(blob.data(), blob.size(), top[0].valueAt);
    std::vector<PropRef> common;
    ReadProps(c2, top[0].valueAt + top[0].size, common);
    const PropRef* nad = Find(common, "NamedActorData");
    if (!nad) return false;

    Cur c3(blob.data(), blob.size(), nad->valueAt);
    int32_t cnt = 0;
    if (!ArrayOfStructHeader(c3, cnt)) return false;
    size_t end = nad->valueAt + nad->size;

    for (int32_t i = 0; i < cnt && !c3.bad; ++i) {
        std::vector<PropRef> ps;
        ReadProps(c3, end, ps);
        if (ps.empty()) break;
        const PropRef* an = Find(ps, "ActorName");
        const PropRef* sn = Find(ps, "BlackboardSnapshot");
        if (!an || !sn) continue;
        Cur cn(blob.data(), blob.size(), an->valueAt);
        BBRange r;
        r.name  = cn.fstr();
        r.begin = sn->valueAt;
        r.end   = sn->valueAt + (size_t)sn->size;
        out.push_back(std::move(r));
    }
    return !out.empty();
}

// ---------------------------------------------------------------------------
bool CollectEditableVars(SaveFile& sf, std::vector<EditableVar>& out,
                         bool lastSectionOnly)
{
    out.clear();
    // name -> index in out
    std::vector<std::pair<std::string, size_t>> index;

    size_t first = 0;
    if (lastSectionOnly && !sf.sections.empty()) first = sf.sections.size() - 1;

    for (size_t si = first; si < sf.sections.size(); ++si) {
        Section& s = sf.sections[si];
        if (!InflateSection(s)) continue;

        std::vector<BB> bbs;
        if (GetBlackboards(s.inflated, bbs)) {
            for (const BB& bb : bbs) {
                if (!InterestingBB(bb.name)) continue;
                std::vector<FoundVar> found;
                ScanBlackboard(s.inflated, bb, found);
                for (const FoundVar& fv : found) {
                    std::string key = bb.name + "/" + fv.name;
                    size_t at = (size_t)-1;
                    for (auto& kv : index) if (kv.first == key) { at = kv.second; break; }
                    if (at == (size_t)-1) {
                        EditableVar ev;
                        ev.blackboard = bb.name;
                        ev.name = fv.name;
                        ev.kind = fv.kind;
                        out.push_back(std::move(ev));
                        at = out.size() - 1;
                        index.emplace_back(key, at);
                    }
                    EditableVar& ev = out[at];
                    ev.sectionIndex.push_back((int)si);
                    ev.offset.push_back(fv.off);
                    ev.bVal = fv.b; ev.iVal = fv.i; ev.fVal = fv.f;   // last wins
                }
            }
        }
        DropInflated(s);
    }
    return !out.empty();
}

namespace {
bool PatchAll(SaveFile& sf, const EditableVar& v, const void* src, size_t n)
{
    for (size_t k = 0; k < v.sectionIndex.size(); ++k) {
        Section& s = sf.sections[v.sectionIndex[k]];
        if (!InflateSection(s)) return false;
        size_t off = v.offset[k];
        if (off + n > s.inflated.size()) return false;
        memcpy(s.inflated.data() + off, src, n);
        s.dirty = true;                      // keeps inflated alive for Rebuild
    }
    return true;
}
} // namespace

bool SetVarBool(SaveFile& sf, const EditableVar& v, bool value)
{
    uint8_t b = value ? 1 : 0;
    return PatchAll(sf, v, &b, 1);
}
bool SetVarInt(SaveFile& sf, const EditableVar& v, int32_t value)
{
    return PatchAll(sf, v, &value, 4);
}
bool SetVarFloat(SaveFile& sf, const EditableVar& v, float value)
{
    return PatchAll(sf, v, &value, 4);
}

// ---------------------------------------------------------------------------
//  JSON header rewrite (textual, so the rest of the blob is untouched)
// ---------------------------------------------------------------------------
bool SetJsonInt(SaveFile& sf, const char* key, long long value)
{
    std::string pat = std::string("\"") + key + "\":";
    size_t at = sf.jsonRaw.find(pat);
    if (at == std::string::npos) return false;
    size_t vs = at + pat.size();
    size_t ve = vs;
    while (ve < sf.jsonRaw.size() &&
           (isdigit((unsigned char)sf.jsonRaw[ve]) || sf.jsonRaw[ve] == '-')) ++ve;
    if (ve == vs) return false;

    char buf[32];
    snprintf(buf, sizeof(buf), "%lld", value);
    sf.jsonRaw = sf.jsonRaw.substr(0, vs) + buf + sf.jsonRaw.substr(ve);

    if (strcmp(key, "rewindLives") == 0)  sf.rewindLives  = value;
    if (strcmp(key, "totalPlayTime") == 0) sf.totalPlayTime = value;
    return true;
}

// ---------------------------------------------------------------------------
//  Rebuild
// ---------------------------------------------------------------------------
bool Rebuild(const SaveFile& sf, std::vector<uint8_t>& out)
{
    out.clear();
    out.reserve((size_t)sf.fileSize + 4096);

    PutU32(out, kMagic);
    PutU32(out, sf.version ? sf.version : 1);
    PutU32(out, (uint32_t)sf.jsonRaw.size());
    out.insert(out.end(), sf.jsonRaw.begin(), sf.jsonRaw.end());

    for (const Section& s : sf.sections) {
        std::vector<uint8_t> body;
        const std::vector<uint8_t>* use = &s.rawCompressed;
        if (s.dirty) {
            if (!RecompressSection(s, body)) return false;
            use = &body;
        }
        PutU32(out, s.index);
        PutFStr(out, s.mapName);
        PutFStr(out, s.actName);
        // compressedLen counts the SerializeCompressed blob PLUS the 4-byte
        // uncompressedLen field that follows it. Verified byte-exact against
        // all 42 reference saves; writing use->size() alone is 4 short.
        PutU32(out, (uint32_t)(use->size() + 4));
        PutU32(out, (uint32_t)s.totalUncompressed);
        out.insert(out.end(), use->begin(), use->end());
    }

    out.insert(out.end(), sf.trailer.begin(), sf.trailer.end());
    return true;
}

bool RepairDigest(std::vector<uint8_t>& data, SaveFile& sf)
{
#ifdef _WIN32
    if (!sf.digestPresent || sf.trailer.size() < 32 ||
        data.size() < 36 ||
        !IsHex32(data.data() + data.size() - 32))
        return false;

    // TheQuarry-Save-Auth algorithm.
    // https://github.com/zukkc/TheQuarry-Save-Auth

    std::vector<uint8_t> transformed;
    transformed.reserve(data.size() - 32);

    for (size_t i = 0; i < data.size() - 32; ++i)
    {
        const uint8_t b = data[i];

        if (b != 0)
            transformed.push_back(b < 128 ? b : 0x3F);
    }

    if (transformed.size() > MAXDWORD)
        return false;

    HCRYPTPROV provider = 0;
    HCRYPTHASH hash = 0;

    if (!CryptAcquireContextW(
            &provider, nullptr, nullptr,
            PROV_RSA_FULL, CRYPT_VERIFYCONTEXT))
        return false;

    BYTE digest[16];
    DWORD size = sizeof(digest);

    const bool ok =
        CryptCreateHash(provider, CALG_MD5, 0, 0, &hash) &&
        (transformed.empty() ||
         CryptHashData(hash, transformed.data(),
                       static_cast<DWORD>(transformed.size()), 0)) &&
        CryptGetHashParam(hash, HP_HASHVAL, digest, &size, 0) &&
        size == sizeof(digest);

    if (hash)
        CryptDestroyHash(hash);

    CryptReleaseContext(provider, 0);

    if (!ok)
        return false;

    static constexpr char hex[] = "0123456789abcdef";
    std::string result;
    result.reserve(32);

    for (uint8_t b : digest)
    {
        result += hex[b >> 4];
        result += hex[b & 0x0F];
    }

    std::copy(result.begin(), result.end(), data.end() - 32);
    std::copy(result.begin(), result.end(), sf.trailer.end() - 32);

    sf.digest = result;
    sf.fileSize = data.size();

    return true;
#else
    return false;
#endif
}

bool CorruptDigest(SaveFile& sf)
{
    if (!sf.digestPresent || sf.trailer.size() < 32) return false;
    // The digest is the last 32 bytes of the trailer.
    size_t at = sf.trailer.size() - 32;
    uint8_t& c = sf.trailer[at];
    c = (c == '0') ? '1' : '0';
    sf.digest.assign((const char*)sf.trailer.data() + at, 32);
    return true;
}

// ===========================================================================
//  Marking collectibles as found
//
//  A save records only what was actually collected: there are no false entries
//  for undiscovered clues or tarot cards, the pair simply does not exist. So
//  "mark as collected" is an insert, not a flip.
//
//  Inserting grows the blob, so every enclosing property Size grows by the same
//  delta and the array count by one. Containment chain:
//
//      Data > GFSaveGameData > NamedGlobalBlackboardSnapshots
//           > [BlackboardName == "RunthroughCollectables"] > Snapshot
//           > NameValuePairs > Bools        <- insert here
// ===========================================================================
namespace {

void PutU32At(std::vector<uint8_t>& b, size_t at, uint32_t v)
{
    memcpy(b.data() + at, &v, 4);
}
int32_t GetI32At(const std::vector<uint8_t>& b, size_t at)
{
    int32_t v; memcpy(&v, b.data() + at, 4); return v;
}
void PutI32(std::vector<uint8_t>& v, int32_t x)
{
    v.insert(v.end(), (uint8_t*)&x, (uint8_t*)&x + 4);
}
void PutFStr(std::vector<uint8_t>& v, const char* s)
{
    uint32_t n = (uint32_t)strlen(s) + 1;
    v.insert(v.end(), (uint8_t*)&n, (uint8_t*)&n + 4);
    v.insert(v.end(), s, s + n);      // includes the NUL
}

// One collectible pair, ready to splice in.
std::vector<uint8_t> BuildPair(const std::string& id, bool value)
{
    std::vector<uint8_t> e;
    PutFStr(e, "Name");
    PutFStr(e, "NameProperty");
    PutI32(e, (int32_t)(4 + id.size() + 1));   // FString payload size
    PutI32(e, 0);                              // ArrayIndex
    e.push_back(0);                            // hasPropertyGuid
    PutFStr(e, id.c_str());

    PutFStr(e, "Value");
    PutFStr(e, "BoolProperty");
    PutI32(e, 0);                              // BoolProperty carries no value
    PutI32(e, 0);
    e.push_back(value ? 1 : 0);                // the value lives in the tag
    e.push_back(0);                            // hasPropertyGuid

    PutFStr(e, "None");
    return e;
}

} // namespace

// ---------------------------------------------------------------------------
bool AddCollectible(SaveFile& sf, const std::string& name, bool value)
{
    if (sf.sections.empty() || name.empty()) return false;
    Section& sec = sf.sections.back();          // the state the game resumes
    if (!InflateSection(sec)) return false;
    std::vector<uint8_t>& b = sec.inflated;

    // --- walk down, recording each container's Size field -------------------
    std::vector<size_t> chain;

    Cur c(b.data(), b.size());
    if (!ReadGvasHeader(c)) return false;
    std::vector<PropRef> top;
    ReadProps(c, b.size(), top);
    if (top.empty()) return false;
    const PropRef data = top[0];
    chain.push_back(data.sizeAt);

    Cur c2(b.data(), b.size(), data.valueAt);
    std::vector<PropRef> common;
    ReadProps(c2, data.valueAt + data.size, common);
    const PropRef* gf = Find(common, "GFSaveGameData");
    if (!gf) return false;
    chain.push_back(gf->sizeAt);

    Cur c3(b.data(), b.size(), gf->valueAt);
    std::vector<PropRef> sub;
    ReadProps(c3, gf->valueAt + gf->size, sub);
    const PropRef* ng = Find(sub, "NamedGlobalBlackboardSnapshots");
    if (!ng) return false;
    chain.push_back(ng->sizeAt);

    Cur c4(b.data(), b.size(), ng->valueAt);
    int32_t cnt = 0;
    if (!ArrayOfStructHeader(c4, cnt)) return false;
    size_t ngEnd = ng->valueAt + ng->size;

    PropRef snapshot;
    bool found = false;
    for (int32_t i = 0; i < cnt && !c4.bad && !found; ++i) {
        std::vector<PropRef> ps;
        ReadProps(c4, ngEnd, ps);
        if (ps.empty()) break;
        const PropRef* nm = Find(ps, "BlackboardName");
        const PropRef* sn = Find(ps, "Snapshot");
        if (!nm || !sn) continue;
        Cur cn(b.data(), b.size(), nm->valueAt);
        if (cn.fstr() == "RunthroughCollectables") { snapshot = *sn; found = true; }
    }
    if (!found) return false;
    chain.push_back(snapshot.sizeAt);

    // group -> category array holding the booleans
    Cur c5(b.data(), b.size(), snapshot.valueAt);
    std::vector<PropRef> groups;
    ReadProps(c5, snapshot.valueAt + snapshot.size, groups);

    PropRef group, cat;
    bool haveCat = false;
    for (const PropRef& g : groups) {
        Cur cg(b.data(), b.size(), g.valueAt);
        std::vector<PropRef> cats;
        ReadProps(cg, g.valueAt + g.size, cats);
        for (const PropRef& k : cats) {
            if (k.kind != PropKind::Array) continue;
            if (k.name != "Bools") continue;
            group = g; cat = k; haveCat = true; break;
        }
        if (haveCat) break;
    }
    if (!haveCat) return false;
    chain.push_back(group.sizeAt);
    chain.push_back(cat.sizeAt);

    // --- splice ------------------------------------------------------------
    std::vector<uint8_t> elem = BuildPair(name, value);
    size_t insertAt = cat.valueAt + (size_t)cat.size;
    if (insertAt > b.size()) return false;

    b.insert(b.begin() + (ptrdiff_t)insertAt, elem.begin(), elem.end());
    int32_t delta = (int32_t)elem.size();

    // array element count
    int32_t n = GetI32At(b, cat.valueAt);
    PutU32At(b, cat.valueAt, (uint32_t)(n + 1));

    // every enclosing Size grows by the same amount
    for (size_t at : chain)
        PutU32At(b, at, (uint32_t)(GetI32At(b, at) + delta));

    sec.totalUncompressed = (int64_t)b.size();
    sec.dirty = true;
    return true;
}

// ---------------------------------------------------------------------------
//  Ids observed across retail saves. A save only ever contains what was
//  collected, so this is the union over a full playthrough set rather than a
//  complete manifest - anything not listed here simply has not been seen yet.
// ---------------------------------------------------------------------------
const char* const* KnownCollectibles()
{
    static const char* k[] = {
        // tarot
        "TarotCardCollectableSMG026_Chariot",
        "TarotCardCollectableSMG026_Emperor",
        "TarotCardCollectableSMG026_Hermit",
        "TarotCardCollectableSMG026_HighPriestess",
        "TarotCardCollectableSMG026_Magician",
        "TarotCardCollectableSMG026_Moon",
        "TarotCardCollectableSMG026_Star",
        "TarotCardCollectableSMG026_Strength",
        "TarotCardCollectableSMG026_Sun",
        "TarotCardCollectableSMG026_Temperance",
        "TarotCardCollectableSMG026_WheelOfFortune",
        // clues
        "ClueCollectableSMG026_Clue_AncestralPortrait",
        "ClueCollectableSMG026_Clue_BloodiedCollar",
        "ClueCollectableSMG026_Clue_CampLetter",
        "ClueCollectableSMG026_Clue_CampersPhoto",
        "ClueCollectableSMG026_Clue_CharredSheriffsBadge",
        "ClueCollectableSMG026_Clue_CounsellorsLedger",
        "ClueCollectableSMG026_Clue_DamagedMemorabilia",
        "ClueCollectableSMG026_Clue_EscapologyTrunk",
        "ClueCollectableSMG026_Clue_FamilyPhoto",
        "ClueCollectableSMG026_Clue_HackettFamilyTree",
        "ClueCollectableSMG026_Clue_HarumScarumPoster",
        "ClueCollectableSMG026_Clue_HuntingTrophyWall",
        "ClueCollectableSMG026_Clue_LodgeRenovationPlans",
        "ClueCollectableSMG026_Clue_LostBelongings",
        "ClueCollectableSMG026_Clue_NewspaperHeadlineScrap",
        "ClueCollectableSMG026_Clue_NoSwimmingSign",
        "ClueCollectableSMG026_Clue_OldQuarryTools",
        "ClueCollectableSMG026_Clue_PoliceCarKeys",
        "ClueCollectableSMG026_Clue_ScrawledLimerick",
        "ClueCollectableSMG026_Clue_TrailCamera",
        // map locations
        "MapLocationDataSMG026_MapLocation_Boathouse",
        "MapLocationDataSMG026_MapLocation_CampCabins",
        "MapLocationDataSMG026_MapLocation_CampLodge",
        "MapLocationDataSMG026_MapLocation_CampStore",
        "MapLocationDataSMG026_MapLocation_ExcavationSite",
        "MapLocationDataSMG026_MapLocation_Firepit",
        "MapLocationDataSMG026_MapLocation_HackettHouse",
        "MapLocationDataSMG026_MapLocation_HackettScrap",
        "MapLocationDataSMG026_MapLocation_Island",
        "MapLocationDataSMG026_MapLocation_LakeSeptimus",
        "MapLocationDataSMG026_MapLocation_PoolHouse",
        "MapLocationDataSMG026_MapLocation_RadioHut",
        "MapLocationDataSMG026_MapLocation_RockyRoad",
        "MapLocationDataSMG026_MapLocation_ShadyGlade",
        "MapLocationDataSMG026_MapLocation_Treehouse",
        // evidence
        "EvidenceCollectableSMG026_Evidence_BloatedCorpse_Underwater",
        "EvidenceCollectableSMG026_Evidence_Clawmarks_journeytoradioshack",
        "EvidenceCollectableSMG026_Evidence_ClumpOfFur_quarrywalk",
        "EvidenceCollectableSMG026_Evidence_KayleesLetter_RyanRun",
        "EvidenceCollectableSMG026_Evidence_TornBags_Storeraid",
        nullptr
    };
    return k;
}


// ---------------------------------------------------------------------------
//  Presentation
// ---------------------------------------------------------------------------
namespace {
struct NamePair { const char* id; const char* pretty; };

const NamePair kChapters[] = {
    {"WoodlandRoad","Woodland Road"},{"QuarryCamp","Hackett's Quarry"},
    {"EndOfSummerCamp","End of Summer Camp"},{"RetrievingBags","Retrieving Bags"},
    {"CantLeave","Can't Leave"},{"StoreRaid","Store Raid"},
    {"WoodlandRomance","Woodland Romance"},{"Boathouse","Boathouse"},
    {"FirepitPlanning","Firepit Planning"},{"TreehouseDiscovery","Treehouse Discovery"},
    {"OfficeReturn","Return to the Office"},{"IslandEscape","Island Escape"},
    {"LodgeMedical","Lodge Medical"},{"RadioShack","Radio Shack"},
    {"WoodlandChased","Chased Through Woods"},{"CampCabinsAftermath","Camp Cabins Aftermath"},
    {"EmmaAlone","Emma Alone"},{"LauraReturns","Laura Returns"},
    {"BeginFlashback","Flashback Begins"},{"PrisonFlashbacks","Prison Flashbacks"},
    {"FlashbackInterlude","Flashback Interlude"},{"EscapingPrison","Escaping Prison"},
    {"EndFlashback","Flashback Ends"},{"Quarrymine","Quarry Mine"},
    {"Hackettbasement","Hackett Basement"},{"HackettHouseRumble","Hackett House Rumble"},
    {"MiddleStormShelter","Storm Shelter"},{"ChrisUnleashed","Chris Unleashed"},
    {"MaxIsland","Max on the Island"},{"Freakshowsitearrive","Freak Show Site"},
    {"CabinsFinal","Cabins Finale"},{"Minivan","Minivan"},
    {"ConspiracyTheorist","Conspiracy Theorist"},
};

const NamePair kChars[] = {
    {"Laura","Laura Kearney"},{"Abigail","Abigail Blyg"},{"Emma","Emma Mountebank"},
    {"Jacob","Jacob Custos"},{"Dylan","Dylan Lenivy"},{"Kaitlyn","Kaitlyn Ka"},
    {"Nicholas","Nick Furcillo"},{"Ryan","Ryan Erzahler"},{"Max","Max Brinly"},
    {"Chris","Chris Hackett"},{"Bobby","Bobby Hackett"},{"Caleb","Caleb Hackett"},
    {"Kaylee","Kaylee Hackett"},{"Travis","Travis Hackett"},
    {"Constance","Constance Hackett"},{"Jedediah","Jedediah Hackett"},{"Silas","Silas"},
};

std::string SplitCamel(const std::string& s)
{
    std::string o;
    for (size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        if (i > 0 && (unsigned char)c < 128) {
            bool up = isupper((unsigned char)c) != 0;
            bool pl = islower((unsigned char)s[i-1]) || isdigit((unsigned char)s[i-1]);
            bool nl = (i + 1 < s.size()) && islower((unsigned char)s[i+1]);
            bool pu = isupper((unsigned char)s[i-1]) != 0;
            if (up && (pl || (pu && nl))) o.push_back(' ');
        }
        o.push_back(c);
    }
    return o;
}

const char* Lookup(const NamePair* t, size_t n, const std::string& id)
{
    for (size_t i = 0; i < n; ++i) if (id == t[i].id) return t[i].pretty;
    return nullptr;
}
} // namespace

std::string PrettyChapter(const std::string& id)
{
    if (id.empty()) return "-";
    if (const char* p = Lookup(kChapters, sizeof(kChapters)/sizeof(*kChapters), id)) return p;
    return SplitCamel(id);
}
std::string PrettyCharacter(const std::string& id)
{
    if (id.empty()) return "-";
    if (const char* p = Lookup(kChars, sizeof(kChars)/sizeof(*kChars), id)) return p;
    return SplitCamel(id);
}
std::string PrettyAct(const std::string& id)
{
    if (id.empty()) return "-";
    if (id.size() > 3 && id.compare(0, 3, "Act") == 0) return "Act " + id.substr(3);
    return id;
}
std::string PrettyMode(const std::string& id)
{
    return id.empty() ? "-" : SplitCamel(id);
}

// bAct6Variant_RyanCutDylansArmOff -> "Act 6: Ryan Cut Dylans Arm Off"
std::string PrettyVarName(const std::string& id)
{
    std::string s = id;
    if (s.size() > 1 && s[0] == 'b' && isupper((unsigned char)s[1])) s = s.substr(1);
    if (s.compare(0, 3, "Act") == 0) {
        size_t us = s.find('_');
        if (us != std::string::npos) {
            std::string act = s.substr(0, us);
            std::string rest = s.substr(us + 1);
            size_t vp = act.find("Variant");
            if (vp != std::string::npos) act = act.substr(0, vp);
            return SplitCamel(act) + ": " + SplitCamel(rest);
        }
    }
    if (s.compare(0, 2, "f_") == 0) s = s.substr(2);
    for (char& c : s) if (c == '_') c = ' ';
    return SplitCamel(s);
}

std::string FormatPlayTime(int64_t sec)
{
    if (sec <= 0) return "-";
    long long h = sec / 3600, m = (sec % 3600) / 60;
    char b[64];
    if (h) snprintf(b, sizeof(b), "%lldh %02lldm", h, m);
    else   snprintf(b, sizeof(b), "%lldm", m);
    return b;
}

std::string FormatSaveTime(const std::string& raw)
{
    if (raw.size() >= 19 && raw[4]=='.' && raw[7]=='.' && raw[10]=='-') {
        std::string o = raw;
        o[4]='-'; o[7]='-'; o[10]=' '; o[13]=':'; o[16]=':';
        return o.substr(0, 16);
    }
    return raw.empty() ? "-" : raw;
}

std::wstring Widen(const std::string& s)
{
#ifdef _WIN32
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
#else
    return std::wstring(s.begin(), s.end());
#endif
}

std::string Narrow(const std::wstring& s)
{
#ifdef _WIN32
    if (s.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0, nullptr, nullptr);
    std::string o((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), &o[0], n, nullptr, nullptr);
    return o;
#else
    return std::string(s.begin(), s.end());
#endif
}

} // namespace quarry
