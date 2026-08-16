// ============================================================================
//  blobvars.cpp - spatial values and relationship adjustments.
//
//  KW_Location / KW_LastKnownPosition / KW_Transform are StructProperty values
//  whose struct name is BlackboardDataBlob. That is not an opaque blob: it is a
//  nested GVAS property list wrapping a byte array.
//
//      FString "RawBlob"
//      FString "ArrayProperty"
//      i32     Size
//      i32     ArrayIndex
//      FString "ByteProperty"      inner element type
//      u8      hasPropertyGuid
//      i32     count               payload length in bytes
//      u8      payload[count]
//      FString "None"
//
//  count is 12 for an FVector and 40 for an FTransform, in both cases plain
//  little-endian floats in Unreal units (centimetres):
//
//      FVector    : X Y Z
//      FTransform : Quat X Y Z W | Translation X Y Z | Scale X Y Z
//
//  Both are fixed width, so writing them is a memcpy like every other edit
//  here - no resizing, no reserialisation.
// ============================================================================
#include "quarrysave.h"
#include <cstring>
#include <cstdio>
#include <cstdlib>

namespace quarry {

namespace {

const void* Scan(const void* hay, size_t hn, const void* nee, size_t nn)
{
    if (nn == 0 || hn < nn) return nullptr;
    const uint8_t* h = (const uint8_t*)hay;
    const uint8_t* n = (const uint8_t*)nee;
    const uint8_t* end = h + (hn - nn);
    for (const uint8_t* p = h; p <= end; ++p)
        if (p[0] == n[0] && memcmp(p, n, nn) == 0) return p;
    return nullptr;
}

// Read an FString at p; returns false on anything implausible.
bool ReadFStr(const std::vector<uint8_t>& b, size_t& p, std::string& out)
{
    if (p + 4 > b.size()) return false;
    int32_t n;
    memcpy(&n, b.data() + p, 4);
    p += 4;
    if (n <= 0 || (size_t)n > b.size() - p || n > (1 << 20)) return false;
    out.assign((const char*)b.data() + p, (size_t)n - 1);
    p += (size_t)n;
    return true;
}

// Parse the RawBlob wrapper starting at the struct's value offset.
// On success payloadOff/payloadLen describe the byte array.
bool ParseRawBlob(const std::vector<uint8_t>& b, size_t at,
                  size_t& payloadOff, int32_t& payloadLen)
{
    size_t p = at;
    std::string name, type, inner;
    if (!ReadFStr(b, p, name) || name != "RawBlob")       return false;
    if (!ReadFStr(b, p, type) || type != "ArrayProperty") return false;
    if (p + 8 > b.size()) return false;
    p += 8;                                   // Size, ArrayIndex
    if (!ReadFStr(b, p, inner) || inner != "ByteProperty") return false;
    if (p + 1 + 4 > b.size()) return false;
    p += 1;                                   // hasPropertyGuid
    memcpy(&payloadLen, b.data() + p, 4);
    p += 4;
    if (payloadLen < 0 || (size_t)payloadLen > b.size() - p) return false;
    payloadOff = p;
    return true;
}

// Walk back from a struct-name hit to recover the property's Size field and
// the enclosing pair's Name value.
bool NameBefore(const std::vector<uint8_t>& b, size_t structNameAt, std::string& out)
{
    static const char kNP[] = "NameProperty";
    size_t best = (size_t)-1;
    // nearest preceding NameProperty tag
    for (size_t i = structNameAt; i-- > sizeof(kNP);) {
        if (b[i] == 'N' && i + sizeof(kNP) - 1 <= b.size() &&
            memcmp(b.data() + i, kNP, sizeof(kNP) - 1) == 0) { best = i; break; }
    }
    if (best == (size_t)-1) return false;
    size_t p = best + sizeof(kNP);            // past the NUL
    if (p + 9 > b.size()) return false;
    p += 4 + 4 + 1;                           // Size, ArrayIndex, hasGuid
    return ReadFStr(b, p, out);
}

} // namespace

// ---------------------------------------------------------------------------
bool CollectBlobVars(SaveFile& sf, std::vector<BlobVar>& out, bool lastSectionOnly)
{
    out.clear();
    static const char kStruct[] = "BlackboardDataBlob";

    size_t first = 0;
    if (lastSectionOnly && !sf.sections.empty()) first = sf.sections.size() - 1;

    for (size_t si = first; si < sf.sections.size(); ++si) {
        Section& s = sf.sections[si];
        if (!InflateSection(s)) continue;
        const std::vector<uint8_t>& b = s.inflated;

        // Attribute each blob to its blackboard by containment. Walking the
        // property tree gives correct names; scanning backwards for a nearby
        // string does not, because the KW_ pairs sit many levels deep.
        // Every KW_ blob lives in NamedActorData, one snapshot per actor, so
        // that is the list that yields useful names.
        std::vector<BBRange> ranges;
        GetActorRanges(b, ranges);
        {
            std::vector<BBRange> bbs;
            GetBlackboardRanges(b, bbs);
            ranges.insert(ranges.end(), bbs.begin(), bbs.end());
        }

        size_t pos = 0;
        while (pos < b.size()) {
            const uint8_t* hit = (const uint8_t*)Scan(b.data() + pos, b.size() - pos,
                                                      kStruct, sizeof(kStruct) - 1);
            if (!hit) break;
            size_t at = (size_t)(hit - b.data());
            pos = at + sizeof(kStruct) - 1;

            size_t valueAt = at + sizeof(kStruct) + 16 + 1;   // NUL, guid, hasGuid
            size_t payOff = 0;
            int32_t payLen = 0;
            if (!ParseRawBlob(b, valueAt, payOff, payLen)) continue;
            if (payLen != 12 && payLen != 40) continue;

            std::string nm, owner;
            if (!NameBefore(b, at, nm)) nm = "KW_?";
            for (const BBRange& r : ranges)
                if (at >= r.begin && at < r.end) { owner = r.name; break; }

            BlobVar bv;
            bv.name  = nm;
            bv.blackboard = owner;
            bv.kind  = (payLen == 40) ? BlobKind::Transform : BlobKind::Vector;
            bv.count = payLen / 4;
            memcpy(bv.f, b.data() + payOff, (size_t)payLen);

            BlobVar* dst = nullptr;
            for (BlobVar& e : out)
                if (e.name == bv.name && e.kind == bv.kind &&
                    memcmp(e.f, bv.f, (size_t)payLen) == 0) { dst = &e; break; }
            if (!dst) { out.push_back(bv); dst = &out.back(); }
            dst->sectionIndex.push_back((int)si);
            dst->offset.push_back(payOff);
        }
        DropInflated(s);
    }
    return !out.empty();
}

bool SetBlobFloats(SaveFile& sf, const BlobVar& bv, const float* f, int count)
{
    if (count != bv.count) return false;
    for (size_t k = 0; k < bv.sectionIndex.size(); ++k) {
        Section& s = sf.sections[bv.sectionIndex[k]];
        if (!InflateSection(s)) return false;
        size_t off = bv.offset[k];
        if (off + (size_t)count * 4 > s.inflated.size()) return false;
        memcpy(s.inflated.data() + off, f, (size_t)count * 4);
        s.dirty = true;
    }
    return true;
}

// ---------------------------------------------------------------------------
bool CollectRelations(SaveFile& sf, std::vector<RelationVar>& out, bool lastSectionOnly)
{
    out.clear();
    static const char kPre[] = "Relationship_";
    static const char kStr[] = "StrProperty";

    size_t first = 0;
    if (lastSectionOnly && !sf.sections.empty()) first = sf.sections.size() - 1;

    for (size_t si = first; si < sf.sections.size(); ++si) {
        Section& s = sf.sections[si];
        if (!InflateSection(s)) continue;
        const std::vector<uint8_t>& b = s.inflated;

        size_t pos = 0;
        while (pos < b.size()) {
            const uint8_t* hit = (const uint8_t*)Scan(b.data() + pos, b.size() - pos,
                                                      kPre, sizeof(kPre) - 1);
            if (!hit) break;
            size_t at = (size_t)(hit - b.data());
            pos = at + sizeof(kPre) - 1;

            // the name runs to its NUL
            size_t e = at;
            while (e < b.size() && b[e]) ++e;
            std::string name((const char*)b.data() + at, e - at);
            if (name.size() < sizeof(kPre)) continue;

            // its Value is the next StrProperty
            const uint8_t* tp = (const uint8_t*)Scan(b.data() + e,
                                                     (std::min)((size_t)128, b.size() - e),
                                                     kStr, sizeof(kStr) - 1);
            if (!tp) continue;
            size_t p = (size_t)(tp - b.data()) + sizeof(kStr);   // past NUL
            if (p + 9 + 4 > b.size()) continue;
            p += 4 + 4 + 1;                                      // Size, Index, hasGuid
            int32_t len;
            memcpy(&len, b.data() + p, 4);
            p += 4;
            if (len <= 0 || (size_t)len > b.size() - p) continue;

            std::string json((const char*)b.data() + p, (size_t)len - 1);
            size_t k = json.find("currentAdjustment");
            if (k == std::string::npos) continue;
            size_t c = json.find(':', k);
            if (c == std::string::npos) continue;
            int val = atoi(json.c_str() + c + 1);

            std::string rest = name.substr(sizeof(kPre) - 1);
            size_t us = rest.find('_');

            RelationVar rv;
            rv.name  = name;
            rv.from  = (us == std::string::npos) ? rest : rest.substr(0, us);
            rv.to    = (us == std::string::npos) ? ""   : rest.substr(us + 1);
            rv.value = val;

            RelationVar* dst = nullptr;
            for (RelationVar& r : out) if (r.name == rv.name) { dst = &r; break; }
            if (!dst) { out.push_back(rv); dst = &out.back(); }
            dst->sectionIndex.push_back((int)si);
            dst->offset.push_back(p);
            dst->byteLen.push_back((size_t)len - 1);
        }
        DropInflated(s);
    }
    return !out.empty();
}

bool SetRelation(SaveFile& sf, const RelationVar& rv, int value)
{
    char buf[64];
    snprintf(buf, sizeof(buf), "{\"currentAdjustment\":%d}", value);
    std::string body(buf);

    for (size_t k = 0; k < rv.sectionIndex.size(); ++k) {
        size_t want = rv.byteLen[k];
        if (body.size() > want) return false;
        std::string padded = body;
        padded.append(want - body.size(), ' ');

        Section& s = sf.sections[rv.sectionIndex[k]];
        if (!InflateSection(s)) return false;
        size_t off = rv.offset[k];
        if (off + want > s.inflated.size()) return false;
        memcpy(s.inflated.data() + off, padded.data(), want);
        s.dirty = true;
    }
    return true;
}

} // namespace quarry
