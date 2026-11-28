"""Minimal reader/writer for Unity 2018.4 SerializedFile (format v17, no type trees).

Enough to list objects and rewrite individual object payloads, which is what converting a
Windows-built data file for the Mac player needs.
"""
import struct


class SerializedFile:
    def __init__(self, path):
        self.path = path
        self.d = bytearray(open(path, "rb").read())
        d = self.d
        self.metadata_size, self.file_size, self.version, self.data_offset = struct.unpack_from(">IIII", d, 0)
        assert self.version == 17, f"format v{self.version} not supported"
        self.big_endian = d[16]
        p = 20
        end = d.index(b"\0", p)
        self.unity_version = d[p:end].decode(); p = end + 1
        self.platform = struct.unpack_from("<i", d, p)[0]; self.platform_off = p; p += 4
        self.type_tree = d[p]; p += 1
        assert not self.type_tree, "files with type trees not supported"
        ntypes = struct.unpack_from("<i", d, p)[0]; p += 4
        self.types = []
        for _ in range(ntypes):
            cid, stripped, script_idx = struct.unpack_from("<iBh", d, p); p += 7
            if cid == 114:
                p += 16   # script ID hash
            p += 16       # old type hash
            self.types.append(cid)
        nobj = struct.unpack_from("<i", d, p)[0]; p += 4
        self.objects = []   # dicts: path_id, start, size, type_index, class_id, entry_off
        for _ in range(nobj):
            p = (p + 3) & ~3
            pid, start, size, tidx = struct.unpack_from("<qIIi", d, p)
            self.objects.append({"path_id": pid, "start": start, "size": size, "type_index": tidx,
                                 "class_id": self.types[tidx], "entry_off": p})
            p += 20
        self.after_objects = p

    def payload(self, obj):
        s = self.data_offset + obj["start"]
        return bytes(self.d[s:s + obj["size"]])

    def find(self, class_id):
        return [o for o in self.objects if o["class_id"] == class_id]

    def save(self, path, replacements):
        """Write a copy where replacements[path_id] = new payload bytes. Objects are re-laid out
        in their original order, 8-byte aligned (Unity's player alignment)."""
        meta = bytearray(self.d[:self.data_offset])
        body = bytearray()
        for o in sorted(self.objects, key=lambda o: o["start"]):
            data = replacements.get(o["path_id"], self.payload(o))
            while len(body) % 8:
                body.append(0)
            struct.pack_into("<II", meta, o["entry_off"] + 8, len(body), len(data))
            body += data
        struct.pack_into(">I", meta, 4, len(meta) + len(body))
        open(path, "wb").write(bytes(meta) + bytes(body))
