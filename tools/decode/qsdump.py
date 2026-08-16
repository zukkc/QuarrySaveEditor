#!/usr/bin/env python3
"""qsdump.py - decode the compressed payload of a The Quarry save.

The JSON header the C++ manager reads is only a summary. The real state lives
in the zlib-compressed sections: a UE 4.26 GVAS blob whose class is
/Script/SMG026Runtime.SMG026SaveGameObject, holding 76 named GameFlow
blackboards with the actual story flags, relationship values and collectibles.

Usage:
    qsdump.py SaveGame0.sav                 # summary: sections + blackboards
    qsdump.py SaveGame0.sav --story         # decoded story state (the useful one)
    qsdump.py SaveGame0.sav --bb GameState  # one blackboard, fully expanded
    qsdump.py SaveGame0.sav --list          # every blackboard name and size
    qsdump.py SaveGame0.sav --json out.json # machine-readable dump
    qsdump.py SaveGame0.sav --section 3     # pick a checkpoint (default: last)

Pure stdlib. Read-only - never writes a .sav.
"""
import sys, os, json, struct, zlib, argparse

# --------------------------------------------------------------------------
#  Byte reader
# --------------------------------------------------------------------------
class R:
    __slots__ = ('d', 'o')
    def __init__(s, d, o=0): s.d = d; s.o = o
    def u8(s):   v = s.d[s.o]; s.o += 1; return v
    def u16(s):  v = struct.unpack_from('<H', s.d, s.o)[0]; s.o += 2; return v
    def i32(s):  v = struct.unpack_from('<i', s.d, s.o)[0]; s.o += 4; return v
    def u32(s):  v = struct.unpack_from('<I', s.d, s.o)[0]; s.o += 4; return v
    def i64(s):  v = struct.unpack_from('<q', s.d, s.o)[0]; s.o += 8; return v
    def f32(s):  v = struct.unpack_from('<f', s.d, s.o)[0]; s.o += 4; return v
    def guid(s): v = s.d[s.o:s.o+16]; s.o += 16; return v
    def fstr(s):
        n = s.i32()
        if n == 0: return ''
        if n < 0:                                   # UTF-16LE
            n = -n; b = s.d[s.o:s.o+n*2]; s.o += n*2
            return b.decode('utf-16-le', 'replace').rstrip('\0')
        b = s.d[s.o:s.o+n]; s.o += n
        return b.decode('latin1').rstrip('\0')

# --------------------------------------------------------------------------
#  Container: split into checkpoint sections and inflate them
# --------------------------------------------------------------------------
MAGIC = 0x53602673
PKG_TAG = 0x9E2A83C1

def read_sections(path, only=None):
    d = open(path, 'rb').read()
    magic, ver, jlen = struct.unpack_from('<III', d, 0)
    if magic != MAGIC:
        raise SystemExit("%s: not a Quarry save (magic 0x%08X)" % (path, magic))
    meta = json.loads(d[12:12+jlen].rstrip(b'\0'))
    o = 12 + jlen

    def fstr(o):
        n = struct.unpack_from('<i', d, o)[0]; o += 4
        return d[o:o+n-1].decode('latin1'), o + n

    secs = []
    idx = 0
    while o + 36 < len(d):
        mark = o
        o += 4
        try:
            mp, o = fstr(o); act, o = fstr(o)
        except Exception:
            o = mark; break
        o += 8
        tag, blk = struct.unpack_from('<qq', d, o); o += 16
        if tag != PKG_TAG: o = mark; break
        totC, totU = struct.unpack_from('<qq', d, o); o += 16
        n = (totU + blk - 1) // blk
        sizes = []
        for _ in range(n):
            a, b = struct.unpack_from('<qq', d, o); o += 16; sizes.append(a)
        want = (only is None) or (only == idx) or (only == -1)
        blob = b''
        for a in sizes:
            if want: blob += zlib.decompress(d[o:o+a])
            o += a
        secs.append({'index': idx, 'map': mp, 'act': act,
                     'compressed': totC, 'uncompressed': totU,
                     'blob': blob if want else None})
        idx += 1
    digest = d[-32:].decode('latin1') if len(d) >= 32 else ''
    return meta, secs, digest

# --------------------------------------------------------------------------
#  GVAS / FPropertyTag
# --------------------------------------------------------------------------
def read_header(r):
    if r.d[r.o:r.o+4] != b'GVAS':
        raise SystemExit("section is not a GVAS blob")
    r.o += 4
    h = {'saveVer': r.i32(), 'pkgVer': r.i32()}
    h['engine'] = "%d.%d.%d" % (r.u16(), r.u16(), r.u16())
    r.u32(); h['branch'] = r.fstr()
    h['cvFormat'] = r.i32()
    n = r.i32(); h['customVersions'] = n
    r.o += n * 20                     # FGuid + int32 per entry
    h['class'] = r.fstr()
    return h

def read_props(r, end):
    """Sequence of FPropertyTag + value, terminated by the 'None' name.
    NOTE: Size and ArrayIndex are int32 each - not one int64."""
    out = []
    while r.o < end:
        try:
            name = r.fstr()
        except Exception:
            break
        if name in ('None', ''): break
        typ = r.fstr()
        size = r.i32(); r.i32()          # Size, ArrayIndex
        meta = {}
        if typ == 'StructProperty':
            meta['struct'] = r.fstr(); r.guid()
        elif typ == 'BoolProperty':
            meta['val'] = r.u8()
        elif typ in ('ByteProperty', 'EnumProperty'):
            meta['enum'] = r.fstr()
        elif typ in ('ArrayProperty', 'SetProperty'):
            meta['inner'] = r.fstr()
        elif typ == 'MapProperty':
            meta['key'] = r.fstr(); meta['val'] = r.fstr()
        r.u8()                            # HasPropertyGuid
        vs = r.o
        out.append({'name': name, 'type': typ, 'size': size,
                    'meta': meta, 'at': vs})
        r.o = vs + (0 if typ == 'BoolProperty' else size)
    return out

def scalar(blob, p):
    r = R(blob, p['at']); t = p['type']
    if t == 'BoolProperty':  return bool(p['meta'].get('val'))
    if t == 'IntProperty':   return r.i32()
    if t == 'FloatProperty': return round(r.f32(), 4)
    if t in ('StrProperty', 'NameProperty'): return r.fstr()
    if t == 'ObjectProperty': return r.fstr()
    return None

# --------------------------------------------------------------------------
#  Blackboards
# --------------------------------------------------------------------------
def get_blackboards(blob):
    r = R(blob); hdr = read_header(r)
    top = read_props(r, len(blob))
    if not top: return hdr, []
    data = top[0]
    common = read_props(R(blob, data['at']), data['at'] + data['size'])
    gf = next((p for p in common if p['name'] == 'GFSaveGameData'), None)
    if not gf: return hdr, []
    sub = read_props(R(blob, gf['at']), gf['at'] + gf['size'])
    ng = next((p for p in sub if p['name'] == 'NamedGlobalBlackboardSnapshots'), None)
    if not ng: return hdr, []

    r2 = R(blob, ng['at'])
    cnt = r2.i32()
    r2.fstr(); r2.fstr(); r2.i32(); r2.i32(); r2.fstr(); r2.guid(); r2.u8()
    end = ng['at'] + ng['size']
    out = []
    for _ in range(cnt):
        ps = read_props(r2, end)
        if not ps: break
        nm = next((R(blob, p['at']).fstr() for p in ps if p['name'] == 'BlackboardName'), '?')
        sn = next((p for p in ps if p['name'] == 'Snapshot'), None)
        out.append((nm, sn))
    return hdr, out

def decode_blackboard(blob, snap):
    """-> {'NameValuePairs/Bools': [(key, value), ...], ...}

    Two shapes appear: NameValuePairs elements carry a literal Name string,
    VarRefValuePairs elements carry an ObjectProperty pointing at the variable
    object, whose path tail is the readable variable name."""
    if snap is None: return {}
    res = {}
    for grp in read_props(R(blob, snap['at']), snap['at'] + snap['size']):
        for cat in read_props(R(blob, grp['at']), grp['at'] + grp['size']):
            r = R(blob, cat['at'])
            try:
                n = r.i32()
            except Exception:
                continue
            if n == 0: continue
            try:
                r.fstr(); r.fstr(); r.i32(); r.i32(); r.fstr(); r.guid(); r.u8()
            except Exception:
                continue
            end = cat['at'] + cat['size']
            items = []
            for _ in range(n):
                ps = read_props(r, end)
                if not ps: break
                key = None; val = None
                for p in ps:
                    if p['name'] == 'Name':
                        key = R(blob, p['at']).fstr()
                    elif p['name'] == 'VariableReference':
                        inner = read_props(R(blob, p['at']), p['at'] + p['size'])
                        if inner:
                            key = R(blob, inner[0]['at']).fstr()
                    elif p['name'] == 'Value':
                        val = scalar(blob, p)
                        if val is None and p['type'] == 'StructProperty':
                            val = '<%s>' % p['meta'].get('struct', 'struct')
                if key:
                    items.append((key.split(':')[-1], val))
            if items:
                res['%s/%s' % (grp['name'], cat['name'])] = items
    return res

# --------------------------------------------------------------------------
#  Story view - the curated subset worth reading
# --------------------------------------------------------------------------
STORY_BB = ['GameState', 'Relationships', 'RunthroughCollectables',
            'TarotVisitedStatus', 'CharacterStates', 'WolfPack']

def rel_value(v):
    """Relationship values are stored as a JSON string blob."""
    try:
        return json.loads(v).get('currentAdjustment')
    except Exception:
        return v

def story(blob):
    hdr, bbs = get_blackboards(blob)
    bbmap = dict(bbs)
    out = {}

    gs = decode_blackboard(blob, bbmap.get('GameState'))
    flags = [(k, v) for k, v in gs.get('VarRefValuePairs/Bools', [])
             if not k.startswith('GFBlackboardVariable')]
    out['storyVariants'] = flags
    ints = dict(gs.get('VarRefValuePairs/Ints', []))
    strs = dict(gs.get('VarRefValuePairs/Strings', []))
    out['objective'] = next(iter(strs.values()), None)
    out['highestChunkRequired'] = ints.get('HighestChunkRequired')

    rel = decode_blackboard(blob, bbmap.get('Relationships'))
    out['relationships'] = sorted(
        ((k.replace('Relationship_', ''), rel_value(v))
         for k, v in rel.get('NameValuePairs/Strings', [])),
        key=lambda kv: -(kv[1] if isinstance(kv[1], int) else 0))

    col = decode_blackboard(blob, bbmap.get('RunthroughCollectables'))
    cb = col.get('NameValuePairs/Bools', [])
    out['clues']  = sorted(k.replace('ClueCollectableSMG026_Clue_', '')
                           for k, v in cb if k.startswith('ClueCollectable') and v)
    out['tarot']  = sorted(k.replace('TarotCardCollectableSMG026_', '')
                           for k, v in cb if k.startswith('TarotCardCollectable') and v)
    out['paths']  = sorted(k.replace('PathChosenDataSMG026_', '')
                           for k, v in cb if k.startswith('PathChosenData') and v)
    out['maps']   = sorted(k.replace('MapLocationDataSMG026_MapLocation_', '')
                           for k, v in cb if k.startswith('MapLocationData') and v)
    out['tarotVisions'] = [v for _, v in col.get('NameValuePairs/Strings', [])]

    tv = decode_blackboard(blob, bbmap.get('TarotVisitedStatus'))
    out['tarotVisited'] = [k.replace('f_Visited', '')
                           for k, _ in tv.get('VarRefValuePairs/Flags', [])]
    return hdr, out

# --------------------------------------------------------------------------
def main():
    ap = argparse.ArgumentParser(description="Decode a The Quarry .sav payload")
    ap.add_argument('path')
    ap.add_argument('--section', type=int, default=-1,
                    help="checkpoint index (default: last)")
    ap.add_argument('--list',  action='store_true', help="list blackboards")
    ap.add_argument('--bb',    metavar='NAME',      help="expand one blackboard")
    ap.add_argument('--story', action='store_true', help="decoded story state")
    ap.add_argument('--json',  metavar='OUT',       help="write JSON")
    a = ap.parse_args()

    meta, secs, digest = read_sections(a.path, only=None)
    sec = secs[a.section]
    blob = sec['blob']

    if not (a.list or a.bb or a.story or a.json):
        print("%s" % os.path.basename(a.path))
        print("  chapter   %s / %s" % (meta.get('currentChapter'), meta.get('currentActName')))
        print("  character %s" % meta.get('currentBaseCharacter'))
        print("  playtime  %ds   rewinds %s" % (meta.get('totalPlayTime'), meta.get('rewindLives')))
        print("  digest    %s" % digest)
        print("  sections  %d" % len(secs))
        for s in secs:
            print("     [%2d] %-24s %-9s %8d -> %9d" %
                  (s['index'], s['map'], s['act'], s['compressed'], s['uncompressed']))
        hdr, bbs = get_blackboards(blob)
        print("  GVAS      %s  UE%s  %d blackboards" % (hdr['class'], hdr['engine'], len(bbs)))
        return

    if a.list:
        hdr, bbs = get_blackboards(blob)
        print("section %d  %s/%s  -  %d blackboards" %
              (sec['index'], sec['map'], sec['act'], len(bbs)))
        for nm, sn in bbs:
            print("   %-42s %8d bytes" % (nm, sn['size'] if sn else 0))
        return

    if a.bb:
        hdr, bbs = get_blackboards(blob)
        m = dict(bbs)
        if a.bb not in m:
            print("no such blackboard. --list to see them all."); return
        d = decode_blackboard(blob, m[a.bb])
        for k, items in d.items():
            print("== %s  (%d)" % (k, len(items)))
            for key, val in items:
                print("   %-58s %s" % (key[:58], val))
        return

    hdr, st = story(blob)
    if a.json:
        json.dump({'meta': meta, 'digest': digest, 'gvas': hdr,
                   'section': {k: sec[k] for k in ('index','map','act','uncompressed')},
                   'story': st}, open(a.json, 'w'), indent=2, default=str)
        print("wrote", a.json)
        return

    print("=== %s  (%s / %s) ===" % (os.path.basename(a.path), sec['map'], sec['act']))
    print("\nObjective: %s" % st['objective'])
    print("\nStory variant flags:")
    for k, v in st['storyVariants']:
        print("   %-46s %s" % (k, v))
    print("\nRelationships (%d):" % len(st['relationships']))
    for k, v in st['relationships'][:24]:
        print("   %-38s %+d" % (k, v) if isinstance(v, int) else "   %-38s %s" % (k, v))
    print("\nTarot cards (%d): %s" % (len(st['tarot']), ', '.join(st['tarot'])))
    print("Tarot visions (%d): %s" % (len(st['tarotVisions']), ', '.join(st['tarotVisions'])))
    print("Clues (%d): %s" % (len(st['clues']), ', '.join(st['clues'][:18])))
    print("Map locations (%d): %s" % (len(st['maps']), ', '.join(st['maps'])))
    print("Path choices (%d)" % len(st['paths']))

if __name__ == '__main__':
    main()
