"""Parse Unity 2018.2-2018.4 (format 201802150) Direct3D 11 shader subprograms.

A Shader's compiled programs live in one LZ4 block (Shader.compressedBlob). Decompressed:

    uint32 count
    count x (uint32 offset, uint32 length)      -> one entry per subprogram
    entry:
        int32  version                          (201802150)
        int32  programType
        int32  stats[4]                         (ALU, TEX, flow, temp registers)
        vector<string> keywords
        vector<byte>   programCode              (Unity prefix, then a DXBC container)
        -- parameters (reverse-engineered from the Ori and the Will of the Wisps PC data) --
        int32  bindChannelSourceMap
        vector<(int32 source, int32 target)> bindChannels
        vector<ConstantBuffer>                  (entry 0 is an unnamed placeholder buffer)
            string name; int32 size;
            vector<Var> vars: string name; int32 type, rows, cols, isMatrix, arraySize, offset
            int32 structCount                   (always 0 in this game)
        vector<Resource>
            string name; int32 kind;
            kind 0 (texture): int32 bindPoint (t#), int32 samplerBindPoint (s#, -1 = none),
                              int32 dimension*2 | multisampled
            kind 1 (cbuffer): int32 bindPoint (b#), int32 unused
            kind 2 (structured buffer): int32 bindPoint (t#), int32 unused
            kind 4 (standalone sampler, often unnamed): int32 bindPoint (s#), int32 packed state

Strings are int32 length + bytes, padded to 4 bytes. Everything is little-endian.
"""
import struct
from dataclasses import dataclass, field

SUPPORTED_VERSION = 201802150


FILTERS = ("point", "linear", "trilinear")
WRAPS = ("repeat", "clamp", "mirror", "mirroronce")


def inline_sampler_name(state, bind):
    """Name for an inline sampler state (Unity strips the names in player data), spelled the way
    HLSLcc's Metal backend recognises inline samplers, so it emits a constexpr sampler instead of
    a sampler slot nobody binds. Packed state: filter in bits 0-1, then 2 bits per axis for the
    U, V and W wrap modes, bit 8 = depth compare."""
    f = FILTERS[min(state & 3, 2)]
    u, v, w = (state >> 2) & 3, (state >> 4) & 3, (state >> 6) & 3
    wrap = WRAPS[u] if u == v == w else f"{WRAPS[u]}u_{WRAPS[v]}v_{WRAPS[w]}w"
    cmp = "_compare" if state & 0x100 else ""
    return f"sampler_{f}_{wrap}{cmp}_s{bind}"


@dataclass
class Var:
    name: str
    type: int        # Unity: 0 float, 1 int, 2 bool, 3 half, 5 uint
    rows: int
    cols: int
    is_matrix: bool
    array_size: int  # 0 = not an array
    offset: int


@dataclass
class ConstantBuffer:
    name: str
    size: int
    vars: list = field(default_factory=list)


@dataclass
class Resource:
    name: str
    kind: str        # "texture", "cbuffer", "buffer" or "sampler"
    bind_point: int
    sampler: int = -1
    dimension: int = 0   # Unity TextureDimension: 2 = 2D, 3 = 3D, 4 = Cube, 5 = 2DArray, 6 = CubeArray
    multisampled: bool = False


@dataclass
class SubProgram:
    version: int
    program_type: int
    keywords: list
    dxbc: bytes
    code_prefix: bytes
    source_map: int
    bind_channels: list
    cbuffers: list
    resources: list


class Reader:
    def __init__(self, data, pos=0, end=None):
        self.d, self.p, self.end = data, pos, len(data) if end is None else end

    def i32(self):
        v = struct.unpack_from("<i", self.d, self.p)[0]
        self.p += 4
        return v

    def bytes_(self):
        n = self.i32()
        if n < 0 or self.p + n > self.end:
            raise ValueError(f"bad byte array length {n} at {self.p}")
        v = self.d[self.p:self.p + n]
        self.p = (self.p + n + 3) & ~3
        return bytes(v)

    def string(self):
        return self.bytes_().decode("utf-8")


def parse_entry(data, off, length):
    r = Reader(data, off, off + length)
    version = r.i32()
    if version != SUPPORTED_VERSION:
        raise ValueError(f"unsupported subprogram format {version}")
    program_type = r.i32()
    r.p += 16  # stats
    keywords = [r.string() for _ in range(r.i32())]
    code = r.bytes_()
    dx = code.find(b"DXBC")
    if dx < 0:
        raise ValueError("no DXBC container in program code")
    source_map = r.i32()
    bind_channels = [(r.i32(), r.i32()) for _ in range(r.i32())]
    cbuffers = []
    for _ in range(r.i32()):
        cb = ConstantBuffer(r.string(), r.i32())
        for _ in range(r.i32()):
            name = r.string()
            t, rows, cols, is_m, arr, offset = (r.i32() for _ in range(6))
            cb.vars.append(Var(name, t, rows, cols, bool(is_m), arr, offset))
        if r.i32() != 0:
            raise ValueError(f"struct parameters in {cb.name} are not supported yet")
        cbuffers.append(cb)
    resources = []
    for _ in range(r.i32()):
        name, kind = r.string(), r.i32()
        if kind == 0:
            bind, sampler, dim = r.i32(), r.i32(), r.i32()
            resources.append(Resource(name, "texture", bind, sampler, dim >> 1, bool(dim & 1)))
        elif kind == 1:
            bind, _unused = r.i32(), r.i32()
            resources.append(Resource(name, "cbuffer", bind))
        elif kind == 2:
            bind, _unused = r.i32(), r.i32()
            resources.append(Resource(name, "buffer", bind))
        elif kind == 4:
            bind, state = r.i32(), r.i32()
            resources.append(Resource(name or inline_sampler_name(state, bind), "sampler", bind, sampler=bind, dimension=state))
        else:
            raise ValueError(f"unknown resource kind {kind} for {name}")
    if r.p != r.end:
        raise ValueError(f"{r.end - r.p} unparsed bytes at end of subprogram")
    return SubProgram(version, program_type, keywords, code[dx:], code[:dx], source_map,
                      bind_channels, [cb for cb in cbuffers if cb.name], resources)


def parse_blob(blob):
    """All subprograms in one decompressed Shader blob, as (index, SubProgram or Exception)."""
    count = struct.unpack_from("<I", blob, 0)[0]
    if count == 0 or 4 + 8 * count > len(blob):
        raise ValueError(f"not a subprogram table (count {count}, blob {len(blob)} bytes)")
    out = []
    for i in range(count):
        off, length = struct.unpack_from("<II", blob, 4 + 8 * i)
        if off + length > len(blob):
            out.append((i, ValueError(f"entry {i} runs past the blob")))
            continue
        try:
            out.append((i, parse_entry(blob, off, length)))
        except Exception as e:  # keep going; report per subprogram
            out.append((i, e))
    return out
