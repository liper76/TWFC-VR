#!/usr/bin/env python3
"""
TWFC-VR Multiplayer Modding SDK CLI (twfc_sdk.py)
Compiles .wfcspec / .obj / .gltf / .glb assets -> .wfcb binaries,
validates Mods/<mod_id>/ packages, scaffolds new mods, and installs cooked .xxx maps.
Zero third-party Python dependencies (pure Python 3.8+ standard library).
"""

import argparse
import base64
import json
import math
import os
import shutil
import struct
import sys
import zlib
from pathlib import Path

WFCB_MAGIC = 0x42434657  # 'WFCB'
WFCB_VERSION = 1

SUB_EMISSIVE = 1 << 0
SUB_DOUBLE_SIDED = 1 << 1
SUB_ADDITIVE = 1 << 2

COL_SOLID = 1 << 0
COL_NO_TRACE = 1 << 1
COL_FLOOR = 1 << 2

MARKER_KINDS = {
    "SPAWN_FFA": 1,
    "SPAWN_AUTOBOT": 2,
    "SPAWN_DECEPTICON": 3,
    "SPAWN_BOSS": 4,
    "JUMPPAD": 5,
    "PICKUP_HEALTH": 6,
    "PICKUP_AMMO": 7,
}


def find_game_root() -> Path:
    here = Path(__file__).resolve()
    # TWFC_SDK/tools/twfc_sdk.py -> root is 2 parents up
    cand = here.parent.parent.parent
    if (cand / "BinariesVR").is_dir() or (cand / "TransGame").is_dir():
        return cand
    cwd = Path.cwd()
    if (cwd / "BinariesVR").is_dir() or (cwd / "TransGame").is_dir():
        return cwd
    return cand


# ---------------------------------------------------------------------------
# Pure-Python Minimal PNG Decoder (RGB/RGBA/Gray/GrayAlpha/Palette, 8-bit)
# ---------------------------------------------------------------------------

def _paeth(a: int, b: int, c: int) -> int:
    p = a + b - c
    pa = abs(p - a)
    pb = abs(p - b)
    pc = abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    if pb <= pc:
        return b
    return c


def decode_png_rgba(path: Path):
    data = path.read_bytes()
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError(f"Not a PNG file: {path}")
    pos = 8
    width = height = bit_depth = color_type = interlace = 0
    idat = bytearray()
    palette = []
    trns = b""
    while pos + 8 <= len(data):
        length = struct.unpack(">I", data[pos:pos + 4])[0]
        ctype = data[pos + 4:pos + 8]
        chunk = data[pos + 8:pos + 8 + length]
        pos += 12 + length
        if ctype == b"IHDR":
            width, height, bit_depth, color_type, comp, flt, interlace = struct.unpack(">IIBBBBB", chunk)
            if bit_depth != 8 or comp != 0 or flt != 0 or interlace != 0:
                raise ValueError(f"Unsupported PNG format (depth={bit_depth}, interlace={interlace}): {path}")
        elif ctype == b"PLTE":
            palette = [(chunk[i], chunk[i + 1], chunk[i + 2]) for i in range(0, len(chunk) - 2, 3)]
        elif ctype == b"tRNS":
            trns = chunk
        elif ctype == b"IDAT":
            idat.extend(chunk)
        elif ctype == b"IEND":
            break

    raw = zlib.decompress(bytes(idat))
    bpp_map = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}
    if color_type not in bpp_map:
        raise ValueError(f"Unsupported PNG color type {color_type}: {path}")
    bpp = bpp_map[color_type]
    stride = width * bpp
    recon = bytearray(height * stride)
    in_pos = 0
    for y in range(height):
        ftype = raw[in_pos]
        in_pos += 1
        row = raw[in_pos:in_pos + stride]
        in_pos += stride
        out_off = y * stride
        for x in range(stride):
            v = row[x]
            a = recon[out_off + x - bpp] if x >= bpp else 0
            b = recon[out_off - stride + x] if y > 0 else 0
            c = recon[out_off - stride + x - bpp] if (x >= bpp and y > 0) else 0
            if ftype == 0:
                r = v
            elif ftype == 1:
                r = (v + a) & 0xFF
            elif ftype == 2:
                r = (v + b) & 0xFF
            elif ftype == 3:
                r = (v + ((a + b) >> 1)) & 0xFF
            elif ftype == 4:
                r = (v + _paeth(a, b, c)) & 0xFF
            else:
                r = v
            recon[out_off + x] = r

    rgba = bytearray(width * height * 4)
    for y in range(height):
        src_off = y * stride
        dst_off = y * width * 4
        if color_type == 6:
            rgba[dst_off:dst_off + width * 4] = recon[src_off:src_off + stride]
        elif color_type == 2:
            for x in range(width):
                s = src_off + x * 3
                d = dst_off + x * 4
                rgba[d:d + 4] = bytes((recon[s], recon[s + 1], recon[s + 2], 255))
        elif color_type == 0:
            for x in range(width):
                g = recon[src_off + x]
                d = dst_off + x * 4
                rgba[d:d + 4] = bytes((g, g, g, 255))
        elif color_type == 4:
            for x in range(width):
                g = recon[src_off + x * 2]
                al = recon[src_off + x * 2 + 1]
                d = dst_off + x * 4
                rgba[d:d + 4] = bytes((g, g, g, al))
        elif color_type == 3:
            for x in range(width):
                idx = recon[src_off + x]
                r, g, b = palette[idx] if idx < len(palette) else (255, 255, 255)
                al = trns[idx] if idx < len(trns) else 255
                d = dst_off + x * 4
                rgba[d:d + 4] = bytes((r, g, b, al))
    return width, height, bytes(rgba)


def encode_png_rgba(width: int, height: int, rgba: bytes) -> bytes:
    def chunk(ctype: bytes, payload: bytes) -> bytes:
        return struct.pack(">I", len(payload)) + ctype + payload + struct.pack(">I", zlib.crc32(ctype + payload) & 0xFFFFFFFF)

    raw = bytearray()
    row_bytes = width * 4
    for y in range(height):
        raw.append(0)
        raw.extend(rgba[y * row_bytes:(y + 1) * row_bytes])
    ihdr = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(bytes(raw), 6)) + chunk(b"IEND", b"")


def make_cybertron_plate_rgba(size: int = 256, base_rgb=(28, 44, 58), line_rgb=(64, 210, 255)):
    buf = bytearray(size * size * 4)
    for y in range(size):
        for x in range(size):
            border = (x < 4 or y < 4 or x >= size - 4 or y >= size - 4)
            subgrid = (x % 64 < 2 or y % 64 < 2)
            diag = abs((x % 128) - (y % 128)) < 2 and (x % 128 < 24 or x % 128 > 104)
            rivet = ((x % 64 in (8, 55)) and (y % 64 in (8, 55)))
            if border or diag:
                r, g, b = line_rgb
            elif subgrid:
                r = (base_rgb[0] * 3 + line_rgb[0]) // 4
                g = (base_rgb[1] * 3 + line_rgb[1]) // 4
                b = (base_rgb[2] * 3 + line_rgb[2]) // 4
            elif rivet:
                r, g, b = min(255, base_rgb[0] + 55), min(255, base_rgb[1] + 55), min(255, base_rgb[2] + 55)
            else:
                panel = ((x // 64 + y // 64) & 1) * 8
                r = min(255, base_rgb[0] + panel)
                g = min(255, base_rgb[1] + panel)
                b = min(255, base_rgb[2] + panel + 2)
            off = (y * size + x) * 4
            buf[off:off + 4] = bytes((r, g, b, 255))
    return size, size, bytes(buf)


# ---------------------------------------------------------------------------
# In-memory WFCB Builder
# ---------------------------------------------------------------------------

def _vec_norm(v):
    ln = math.sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2])
    if ln < 1e-8:
        return (0.0, 0.0, 1.0)
    return (v[0] / ln, v[1] / ln, v[2] / ln)


def _cross(a, b):
    return (
        a[1] * b[2] - a[2] * b[1],
        a[2] * b[0] - a[0] * b[2],
        a[0] * b[1] - a[1] * b[0],
    )


def _sub(a, b):
    return (a[0] - b[0], a[1] - b[1], a[2] - b[2])


def _pack_bgra(rgba_f) -> int:
    r = max(0, min(255, int(round(rgba_f[0] * 255.0))))
    g = max(0, min(255, int(round(rgba_f[1] * 255.0))))
    b = max(0, min(255, int(round(rgba_f[2] * 255.0))))
    a = max(0, min(255, int(round(rgba_f[3] * 255.0))))
    return (a << 24) | (r << 16) | (g << 8) | b


class WfcbBuilder:
    def __init__(self):
        self.textures = []   # dict(name, width, height, rgba)
        self.submeshes = []  # dict(name, bone_name, tex_index, flags, color_rgba, emissive_boost, vertices, indices)
        self.boxes = []      # dict(center, half_extents, axis, flags)
        self.tris = []       # dict(a, b, c, norm)
        self.markers = []    # dict(kind, pos, dir, radius, param, name)
        self._bmin = [1e9, 1e9, 1e9]
        self._bmax = [-1e9, -1e9, -1e9]

    def _expand_bounds(self, p):
        for i in range(3):
            if p[i] < self._bmin[i]:
                self._bmin[i] = p[i]
            if p[i] > self._bmax[i]:
                self._bmax[i] = p[i]

    def add_texture(self, name: str, width: int, height: int, rgba: bytes) -> int:
        assert len(rgba) == width * height * 4
        idx = len(self.textures)
        self.textures.append({"name": name[:31], "width": width, "height": height, "rgba": rgba})
        return idx

    def add_submesh(self, name: str, vertices, indices, bone_name: str = "", tex_index: int = -1,
                    flags: int = 0, color_rgba=(1.0, 1.0, 1.0, 1.0), emissive_boost: float = 0.0):
        for v in vertices:
            self._expand_bounds(v["pos"])
        self.submeshes.append({
            "name": name[:31],
            "bone_name": bone_name[:31],
            "tex_index": tex_index,
            "flags": flags,
            "color_rgba": list(color_rgba),
            "emissive_boost": float(emissive_boost),
            "vertices": vertices,
            "indices": indices,
        })

    def add_box_collider(self, center, half_extents, axis=None, flags: int = COL_SOLID | COL_FLOOR):
        if axis is None:
            axis = ((1.0, 0.0, 0.0), (0.0, 1.0, 0.0), (0.0, 0.0, 1.0))
        self.boxes.append({
            "center": [float(c) for c in center],
            "half_extents": [max(1.0, float(h)) for h in half_extents],
            "axis": [[float(x) for x in row] for row in axis],
            "flags": int(flags),
        })
        for sx in (-1.0, 1.0):
            for sy in (-1.0, 1.0):
                for sz in (-1.0, 1.0):
                    p = [
                        center[k] + sx * half_extents[0] * axis[0][k] + sy * half_extents[1] * axis[1][k] + sz * half_extents[2] * axis[2][k]
                        for k in range(3)
                    ]
                    self._expand_bounds(p)

    def add_tri_collider(self, a, b, c):
        n = _vec_norm(_cross(_sub(b, a), _sub(c, a)))
        self.tris.append({"a": list(a), "b": list(b), "c": list(c), "norm": list(n)})
        self._expand_bounds(a)
        self._expand_bounds(b)
        self._expand_bounds(c)

    def add_marker(self, kind: int, pos, direction=(1.0, 0.0, 0.0), radius: float = 90.0, param: float = 0.0, name: str = ""):
        self.markers.append({
            "kind": int(kind),
            "pos": [float(x) for x in pos],
            "dir": [float(x) for x in direction],
            "radius": float(radius),
            "param": float(param),
            "name": name[:31],
        })
        self._expand_bounds(pos)

    def add_box_mesh_and_collider(self, name: str, center, size_xyz, rot_deg=(0.0, 0.0, 0.0),
                                  tex_index: int = -1, color_rgba=(1.0, 1.0, 1.0, 1.0),
                                  emissive_boost: float = 0.0, flags: int = 0,
                                  collider: bool = True, uv_tile_uu: float = 250.0):
        """Adds an oriented 3D box mesh + exact matching OBB collider."""
        hx, hy, hz = size_xyz[0] * 0.5, size_xyz[1] * 0.5, size_xyz[2] * 0.5
        rx, ry, rz = [math.radians(a) for a in rot_deg]
        # ZYX Euler (yaw around Z, pitch around Y, roll around X)
        cx, sx = math.cos(rx), math.sin(rx)
        cy, sy = math.cos(ry), math.sin(ry)
        cz, sz = math.cos(rz), math.sin(rz)
        ax0 = (cy * cz, cy * sz, -sy)
        ax1 = (sx * sy * cz - cx * sz, sx * sy * sz + cx * cz, sx * cy)
        ax2 = (cx * sy * cz + sx * sz, cx * sy * sz - sx * cz, cx * cy)
        ax0 = _vec_norm(ax0)
        ax1 = _vec_norm(ax1)
        ax2 = _vec_norm(ax2)

        def to_world(lx, ly, lz):
            return (
                center[0] + lx * ax0[0] + ly * ax1[0] + lz * ax2[0],
                center[1] + lx * ax0[1] + ly * ax1[1] + lz * ax2[1],
                center[2] + lx * ax0[2] + ly * ax1[2] + lz * ax2[2],
            )

        def dir_world(nx, ny, nz):
            return _vec_norm((
                nx * ax0[0] + ny * ax1[0] + nz * ax2[0],
                nx * ax0[1] + ny * ax1[1] + nz * ax2[1],
                nx * ax0[2] + ny * ax1[2] + nz * ax2[2],
            ))

        faces = [
            # (normal, u_len, v_len, corners in (lx,ly,lz) CCW)
            ((0, 0, 1), size_xyz[0], size_xyz[1], [(-hx, -hy, hz), (hx, -hy, hz), (hx, hy, hz), (-hx, hy, hz)]),
            ((0, 0, -1), size_xyz[0], size_xyz[1], [(-hx, hy, -hz), (hx, hy, -hz), (hx, -hy, -hz), (-hx, -hy, -hz)]),
            ((1, 0, 0), size_xyz[1], size_xyz[2], [(hx, -hy, -hz), (hx, hy, -hz), (hx, hy, hz), (hx, -hy, hz)]),
            ((-1, 0, 0), size_xyz[1], size_xyz[2], [(-hx, hy, -hz), (-hx, -hy, -hz), (-hx, -hy, hz), (-hx, hy, hz)]),
            ((0, 1, 0), size_xyz[0], size_xyz[2], [(hx, hy, -hz), (-hx, hy, -hz), (-hx, hy, hz), (hx, hy, hz)]),
            ((0, -1, 0), size_xyz[0], size_xyz[2], [(-hx, -hy, -hz), (hx, -hy, -hz), (hx, -hy, hz), (-hx, -hy, hz)]),
        ]
        verts = []
        inds = []
        col_bgra = _pack_bgra(color_rgba)
        us_per = max(1.0, uv_tile_uu)
        for ln, ul, vl, corners in faces:
            wn = dir_world(*ln)
            base_v = len(verts)
            uvs = [(0.0, 0.0), (ul / us_per, 0.0), (ul / us_per, vl / us_per), (0.0, vl / us_per)]
            for idx_c, c in enumerate(corners):
                verts.append({
                    "pos": to_world(*c),
                    "norm": wn,
                    "uv": uvs[idx_c],
                    "bgra": col_bgra,
                })
            inds.extend([base_v, base_v + 1, base_v + 2, base_v, base_v + 2, base_v + 3])

        self.add_submesh(name, verts, inds, bone_name="", tex_index=tex_index,
                         flags=flags, color_rgba=(1.0, 1.0, 1.0, 1.0), emissive_boost=emissive_boost)
        if collider:
            self.add_box_collider(center, (hx, hy, hz), axis=(ax0, ax1, ax2), flags=COL_SOLID | COL_FLOOR)

    def add_mesh_from_obj(self, obj_path: Path, scale: float = 50.0, axis_preset: str = "blender_zup",
                          default_tex_idx: int = -1, bone_override: str = ""):
        """Compiles a Wavefront .obj (+ optional .mtl) into WFCB submeshes, OBB/tri colliders, and markers."""
        def xform(v):
            x, y, z = v[0] * scale, v[1] * scale, v[2] * scale
            if axis_preset == "blender_zup":
                return (y, x, z)
            if axis_preset == "obj_yup":
                return (-z, x, y)
            return (x, y, z)

        def xnorm(n):
            if axis_preset == "blender_zup":
                return _vec_norm((n[1], n[0], n[2]))
            if axis_preset == "obj_yup":
                return _vec_norm((-n[2], n[0], n[1]))
            return _vec_norm(n)

        materials = {}
        raw_lines = obj_path.read_text(encoding="utf-8", errors="ignore").splitlines()
        for ln in raw_lines:
            parts = ln.strip().split(None, 1)
            if parts and parts[0] == "mtllib" and len(parts) > 1:
                mtl_path = obj_path.parent / parts[1].strip()
                if mtl_path.exists():
                    cur_m = None
                    for mln in mtl_path.read_text(encoding="utf-8", errors="ignore").splitlines():
                        mp = mln.strip().split()
                        if not mp:
                            continue
                        if mp[0] == "newmtl" and len(mp) > 1:
                            cur_m = {"kd": [1.0, 1.0, 1.0], "ke": [0.0, 0.0, 0.0], "tex": -1}
                            materials[mp[1]] = cur_m
                        elif cur_m and mp[0] == "Kd" and len(mp) >= 4:
                            cur_m["kd"] = [float(mp[1]), float(mp[2]), float(mp[3])]
                        elif cur_m and mp[0] == "Ke" and len(mp) >= 4:
                            cur_m["ke"] = [float(mp[1]), float(mp[2]), float(mp[3])]
                        elif cur_m and mp[0] == "map_Kd" and len(mp) >= 2:
                            tp = obj_path.parent / mp[-1]
                            if tp.exists() and tp.suffix.lower() == ".png":
                                try:
                                    w, h, rgba = decode_png_rgba(tp)
                                    cur_m["tex"] = self.add_texture(tp.stem, w, h, rgba)
                                except Exception:
                                    pass

        positions, uvs, normals = [], [], []
        groups = {}  # (obj_name, mat_name) -> list of face vertex tuples
        cur_obj = obj_path.stem
        cur_mat = "default"
        for ln in raw_lines:
            s = ln.strip()
            if not s or s.startswith("#"):
                continue
            p = s.split()
            cmd = p[0]
            if cmd == "v" and len(p) >= 4:
                positions.append(xform((float(p[1]), float(p[2]), float(p[3]))))
            elif cmd == "vt" and len(p) >= 3:
                uvs.append((float(p[1]), 1.0 - float(p[2])))
            elif cmd == "vn" and len(p) >= 4:
                normals.append(xnorm((float(p[1]), float(p[2]), float(p[3]))))
            elif cmd in ("o", "g") and len(p) >= 2:
                cur_obj = p[1]
            elif cmd == "usemtl" and len(p) >= 2:
                cur_mat = p[1]
            elif cmd == "f" and len(p) >= 4:
                face_refs = []
                for tok in p[1:]:
                    sp = tok.split("/")
                    vi = int(sp[0]) - 1 if sp[0] else -1
                    ti = int(sp[1]) - 1 if len(sp) > 1 and sp[1] else -1
                    ni = int(sp[2]) - 1 if len(sp) > 2 and sp[2] else -1
                    face_refs.append((vi, ti, ni))
                # Fan triangulate polygons
                for k in range(1, len(face_refs) - 1):
                    groups.setdefault((cur_obj, cur_mat), []).append((face_refs[0], face_refs[k], face_refs[k + 1]))

        for (oname, mname), tris in groups.items():
            upper = oname.upper()
            # Handle marker helper objects
            matched_marker = None
            for kname, kid in MARKER_KINDS.items():
                if upper.startswith(kname):
                    matched_marker = kid
                    break
            pts = [positions[ref[0]] for tri in tris for ref in tri if 0 <= ref[0] < len(positions)]
            if not pts:
                continue
            mn = [min(p[i] for p in pts) for i in range(3)]
            mx = [max(p[i] for p in pts) for i in range(3)]
            ctr = [(mn[i] + mx[i]) * 0.5 for i in range(3)]
            he = [max(2.0, (mx[i] - mn[i]) * 0.5) for i in range(3)]

            if matched_marker is not None:
                rad = max(he[0], he[1], 75.0)
                self.add_marker(matched_marker, ctr, (1.0, 0.0, 0.0), rad, 1100.0 if matched_marker == 5 else 250.0, oname)
                continue
            if upper.startswith("COL_BOX"):
                self.add_box_collider(ctr, he, flags=COL_SOLID | COL_FLOOR)
                continue
            if upper.startswith("COL_MESH"):
                for tri in tris:
                    self.add_tri_collider(positions[tri[0][0]], positions[tri[1][0]], positions[tri[2][0]])
                continue

            bone_target = bone_override
            if upper.startswith("ATTACH_"):
                # ATTACH_b_Head_Crest -> bone b_Head
                rest = oname[7:]
                parts = rest.split("_")
                if len(parts) >= 2 and parts[0].lower() == "b":
                    bone_target = parts[0] + "_" + parts[1]
                else:
                    bone_target = parts[0]

            mat = materials.get(mname, {})
            kd = mat.get("kd", [1.0, 1.0, 1.0])
            ke = mat.get("ke", [0.0, 0.0, 0.0])
            is_emissive = "EMISSIVE" in mname.upper() or "EMISSIVE" in upper or sum(ke) > 0.25
            em_boost = max(sum(ke) * 0.8, 2.2) if is_emissive else 0.0
            sflags = SUB_DOUBLE_SIDED
            if is_emissive:
                sflags |= SUB_EMISSIVE
            col_bgra = _pack_bgra((kd[0], kd[1], kd[2], 1.0))

            verts = []
            inds = []
            for tri in tris:
                p0, p1, p2 = positions[tri[0][0]], positions[tri[1][0]], positions[tri[2][0]]
                fn = _vec_norm(_cross(_sub(p1, p0), _sub(p2, p0)))
                for vi, ti, ni in tri:
                    n = normals[ni] if 0 <= ni < len(normals) else fn
                    uv = uvs[ti] if 0 <= ti < len(uvs) else (0.0, 0.0)
                    verts.append({"pos": positions[vi], "norm": n, "uv": uv, "bgra": col_bgra})
                    inds.append(len(verts) - 1)

            t_idx = mat.get("tex", -1)
            if t_idx < 0 and default_tex_idx >= 0 and not is_emissive:
                t_idx = default_tex_idx
            self.add_submesh(oname, verts, inds, bone_name=bone_target, tex_index=t_idx,
                             flags=sflags, emissive_boost=em_boost)

    def write(self, out_path: Path):
        if self._bmin[0] > self._bmax[0]:
            self._bmin = [0.0, 0.0, 0.0]
            self._bmax = [0.0, 0.0, 0.0]
        out_path.parent.mkdir(parents=True, exist_ok=True)
        with out_path.open("wb") as f:
            hdr = struct.pack(
                "<8I6f2f",
                WFCB_MAGIC, WFCB_VERSION,
                len(self.textures), len(self.submeshes),
                len(self.boxes), len(self.tris), len(self.markers), 0,
                self._bmin[0], self._bmin[1], self._bmin[2],
                self._bmax[0], self._bmax[1], self._bmax[2],
                0.0, 0.0,
            )
            f.write(hdr)
            for tex in self.textures:
                nb = tex["name"].encode("utf-8", errors="ignore")[:31]
                f.write(struct.pack("<2I32s", tex["width"], tex["height"], nb))
                f.write(tex["rgba"])
            for sm in self.submeshes:
                nb = sm["name"].encode("utf-8", errors="ignore")[:31]
                bb = sm["bone_name"].encode("utf-8", errors="ignore")[:31]
                cr = sm["color_rgba"]
                sh = struct.pack(
                    "<32s32siI5f2I",
                    nb, bb, sm["tex_index"], sm["flags"],
                    cr[0], cr[1], cr[2], cr[3], sm["emissive_boost"],
                    len(sm["vertices"]), len(sm["indices"]),
                )
                f.write(sh)
                for v in sm["vertices"]:
                    f.write(struct.pack(
                        "<8fI",
                        v["pos"][0], v["pos"][1], v["pos"][2],
                        v["norm"][0], v["norm"][1], v["norm"][2],
                        v["uv"][0], v["uv"][1], v["bgra"],
                    ))
                if sm["indices"]:
                    f.write(struct.pack(f"<{len(sm['indices'])}I", *sm["indices"]))
            for b in self.boxes:
                ax = b["axis"]
                f.write(struct.pack(
                    "<3f3f9fI",
                    b["center"][0], b["center"][1], b["center"][2],
                    b["half_extents"][0], b["half_extents"][1], b["half_extents"][2],
                    ax[0][0], ax[0][1], ax[0][2],
                    ax[1][0], ax[1][1], ax[1][2],
                    ax[2][0], ax[2][1], ax[2][2],
                    b["flags"],
                ))
            for t in self.tris:
                f.write(struct.pack(
                    "<12f",
                    t["a"][0], t["a"][1], t["a"][2],
                    t["b"][0], t["b"][1], t["b"][2],
                    t["c"][0], t["c"][1], t["c"][2],
                    t["norm"][0], t["norm"][1], t["norm"][2],
                ))
            for mk in self.markers:
                nb = mk["name"].encode("utf-8", errors="ignore")[:31]
                f.write(struct.pack(
                    "<I3f3f2f32s",
                    mk["kind"],
                    mk["pos"][0], mk["pos"][1], mk["pos"][2],
                    mk["dir"][0], mk["dir"][1], mk["dir"][2],
                    mk["radius"], mk["param"], nb,
                ))


# ---------------------------------------------------------------------------
# .wfcspec Compiler (JSON scene / OBJ / textures -> .wfcb)
# ---------------------------------------------------------------------------

def compile_wfcspec(spec_path: Path, mod_dir: Path, out_wfcb: Path):
    spec = json.loads(spec_path.read_text(encoding="utf-8"))
    b = WfcbBuilder()

    # Load explicit textures or generate procedural Cybertronian textures
    tex_map = {}
    for t in spec.get("textures", []):
        tid = t["id"]
        if t.get("procedural") == "cybertron_plate":
            base = tuple(t.get("base_rgb", [26, 44, 58]))
            line = tuple(t.get("line_rgb", [64, 210, 255]))
            w, h, rgba = make_cybertron_plate_rgba(int(t.get("size", 256)), base, line)
            tex_map[tid] = b.add_texture(tid, w, h, rgba)
        elif "png" in t:
            w, h, rgba = decode_png_rgba((spec_path.parent / t["png"]).resolve())
            tex_map[tid] = b.add_texture(tid, w, h, rgba)

    for box in spec.get("boxes", []):
        ti = tex_map.get(box.get("texture", ""), -1)
        col = tuple(box.get("color_rgba", [1.0, 1.0, 1.0, 1.0]))
        em = float(box.get("emissive", 0.0))
        fl = SUB_EMISSIVE if em > 0.1 else 0
        if box.get("additive"):
            fl |= SUB_ADDITIVE
        b.add_box_mesh_and_collider(
            box.get("name", "box"),
            box["center"], box["size"],
            box.get("rot_deg", [0.0, 0.0, 0.0]),
            tex_index=ti, color_rgba=col, emissive_boost=em, flags=fl,
            collider=bool(box.get("collider", True)),
            uv_tile_uu=float(box.get("uv_tile", 260.0)),
        )

    for ob in spec.get("objs", []):
        op = (spec_path.parent / ob["path"]).resolve()
        if not op.exists():
            op = mod_dir / ob["path"]
        ti = tex_map.get(ob.get("texture", ""), -1)
        b.add_mesh_from_obj(
            op,
            scale=float(ob.get("scale", 50.0)),
            axis_preset=ob.get("axis_preset", "blender_zup"),
            default_tex_idx=ti,
            bone_override=ob.get("bone", ""),
        )

    for att in spec.get("attachments", []):
        hx, hy, hz = att["size"][0] * 0.5, att["size"][1] * 0.5, att["size"][2] * 0.5
        c = att["offset"]
        col = tuple(att.get("color_rgba", [1.0, 1.0, 1.0, 1.0]))
        em = float(att.get("emissive", 0.0))
        ti = tex_map.get(att.get("texture", ""), -1)
        b.add_box_mesh_and_collider(
            att.get("name", "att"), c, att["size"], att.get("rot_deg", [0, 0, 0]),
            tex_index=ti, color_rgba=col, emissive_boost=em,
            flags=(SUB_EMISSIVE if em > 0.1 else 0) | SUB_DOUBLE_SIDED,
            collider=False, uv_tile_uu=120.0,
        )
        # Stamp attachment's target bone onto just-added submesh
        b.submeshes[-1]["bone_name"] = att.get("bone", "b_Head")[:31]

    for mk in spec.get("markers", []):
        kind_raw = mk["kind"]
        kid = MARKER_KINDS[kind_raw.upper()] if isinstance(kind_raw, str) else int(kind_raw)
        b.add_marker(
            kid, mk["pos"], mk.get("dir", [1.0, 0.0, 0.0]),
            float(mk.get("radius", 95.0)), float(mk.get("param", 0.0)), mk.get("name", ""),
        )

    b.write(out_wfcb)
    return b


def build_mod(mod_dir: Path) -> int:
    built = 0
    for ext_glob, wfcb_key in [("maps/*.wfcmap", "wfcb"), ("chars/*.wfcchar", "attachment_wfcb")]:
        for jf in sorted(mod_dir.glob(ext_glob)):
            data = json.loads(jf.read_text(encoding="utf-8"))
            src_rel = data.get("source")
            out_rel = data.get(wfcb_key)
            if not src_rel or not out_rel:
                continue
            src_path = mod_dir / src_rel
            out_path = mod_dir / out_rel
            if not src_path.exists():
                print(f"[WARN] Missing source {src_path} for {jf.name}")
                continue
            if src_path.suffix.lower() == ".wfcspec":
                b = compile_wfcspec(src_path, mod_dir, out_path)
            elif src_path.suffix.lower() == ".obj":
                b = WfcbBuilder()
                w, h, rgba = make_cybertron_plate_rgba()
                ti = b.add_texture("cybertron", w, h, rgba)
                b.add_mesh_from_obj(src_path, scale=float(data.get("source_scale", 50.0)), default_tex_idx=ti)
                b.write(out_path)
            else:
                print(f"[WARN] Unsupported source extension {src_path.suffix}")
                continue
            print(f"[BUILD] {out_path.relative_to(mod_dir.parent)} (tex={len(b.textures)} sub={len(b.submeshes)} box={len(b.boxes)} tri={len(b.tris)} markers={len(b.markers)})")
            built += 1
    return built


def validate_wfcb(wfcb_path: Path):
    raw = wfcb_path.read_bytes()
    if len(raw) < 64:
        return False, "File smaller than 64B header"
    hdr = struct.unpack("<8I6f2f", raw[:64])
    if hdr[0] != WFCB_MAGIC or hdr[1] != WFCB_VERSION:
        return False, f"Bad magic/version: {hex(hdr[0])} v{hdr[1]}"
    return True, f"tex={hdr[2]} sub={hdr[3]} boxes={hdr[4]} tris={hdr[5]} markers={hdr[6]} size={len(raw)}B"


def validate_all(mods_dir: Path, game_root: Path, mod_filter: str = "all") -> bool:
    ok = True
    cooked = game_root / "TransGame" / "CookedPC"
    if not mods_dir.is_dir():
        print(f"[ERR] Mods directory not found: {mods_dir}")
        return False
    for mdir in sorted(p for p in mods_dir.iterdir() if p.is_dir()):
        if mod_filter != "all" and mdir.name.lower() != mod_filter.lower():
            continue
        print(f"=== Mod: {mdir.name} ===")
        man = mdir / "manifest.json"
        if man.exists():
            json.loads(man.read_text(encoding="utf-8"))
        for mp in sorted((mdir / "maps").glob("*.wfcmap")):
            d = json.loads(mp.read_text(encoding="utf-8"))
            donor = d.get("donor_pkg", "")
            donor_ok = (cooked / f"{donor}.xxx").exists() or (cooked / "CustomMaps" / f"{donor}.xxx").exists()
            wfcb = mdir / d.get("wfcb", "")
            if wfcb.is_file():
                wok, msg = validate_wfcb(wfcb)
            else:
                wok, msg = False, f"Missing {wfcb}"
            status = "OK" if (wok and donor_ok) else "FAIL"
            print(f"  [MAP:{status}] {d.get('id', mp.stem)} donor={donor}({donor_ok}) {msg}")
            if not (wok and donor_ok):
                ok = False
        for md in sorted((mdir / "modes").glob("*.wfcmod")):
            d = json.loads(md.read_text(encoding="utf-8"))
            rok = bool(d.get("tag")) and bool(d.get("base_rule"))
            print(f"  [MODE:{'OK' if rok else 'FAIL'}] {d.get('tag')} base={d.get('base_rule')} grav={d.get('gravity_scale', 1.0)}")
            ok = ok and rok
        for ch in sorted((mdir / "chars").glob("*.wfcchar")):
            d = json.loads(ch.read_text(encoding="utf-8"))
            wf = d.get("attachment_wfcb", "")
            if wf:
                wok, msg = validate_wfcb(mdir / wf)
            else:
                wok, msg = True, "stats-only"
            print(f"  [CHAR:{'OK' if wok else 'FAIL'}] {d.get('id', ch.stem)} {msg}")
            ok = ok and wok
    return ok


def init_mod(mods_dir: Path, mod_id: str):
    mdir = mods_dir / mod_id
    for sub in ("maps", "modes", "chars", "sources"):
        (mdir / sub).mkdir(parents=True, exist_ok=True)
    (mdir / "manifest.json").write_text(json.dumps({
        "id": mod_id,
        "name": mod_id.replace("_", " ").title(),
        "name_ru": mod_id.replace("_", " ").title(),
        "author": "Community Modder",
        "version": "1.0.0",
        "description": "Custom TWFC-VR SDK Mod",
    }, indent=2, ensure_ascii=False), encoding="utf-8")

    spec_file = mdir / "sources" / f"{mod_id}_arena.wfcspec"
    spec_file.write_text(json.dumps({
        "textures": [
            {"id": "plate", "procedural": "cybertron_plate", "size": 256, "base_rgb": [26, 46, 62], "line_rgb": [64, 215, 255]}
        ],
        "boxes": [
            {"name": "MainFloor", "center": [0, 0, -40], "size": [3200, 3200, 80], "texture": "plate", "collider": True},
            {"name": "TrimNorth", "center": [1560, 0, 18], "size": [60, 3160, 26], "color_rgba": [0.2, 0.85, 1.0, 1.0], "emissive": 2.4, "collider": False},
            {"name": "CoverCenter", "center": [0, 0, 110], "size": [280, 280, 220], "texture": "plate", "collider": True},
        ],
        "markers": [
            {"kind": "SPAWN_AUTOBOT", "pos": [-900, 0, 30], "dir": [1, 0, 0], "name": "Spawn_Aut"},
            {"kind": "SPAWN_DECEPTICON", "pos": [900, 0, 30], "dir": [-1, 0, 0], "name": "Spawn_Dec"},
            {"kind": "SPAWN_FFA", "pos": [0, -900, 30], "dir": [0, 1, 0], "name": "Spawn_FFA"},
        ],
    }, indent=2), encoding="utf-8")

    (mdir / "maps" / f"{mod_id}_arena.wfcmap").write_text(json.dumps({
        "id": f"{mod_id}_arena",
        "name": f"{mod_id.title()} Arena",
        "name_ru": f"Арена {mod_id}",
        "donor_pkg": "MP_ORB_Debris_BASE_m",
        "source": f"sources/{mod_id}_arena.wfcspec",
        "wfcb": f"maps/{mod_id}_arena.wfcb",
        "spawn_offset": [0, 0, 22000],
        "tdm": True,
        "dm": True,
        "boss": True,
    }, indent=2, ensure_ascii=False), encoding="utf-8")

    build_mod(mdir)
    print(f"[INIT] Created starter mod at {mdir}")


def main():
    ap = argparse.ArgumentParser(description="TWFC-VR Multiplayer Modding SDK CLI")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_init = sub.add_parser("init", help="Create a starter mod scaffold in Mods/<mod_id>")
    p_init.add_argument("mod_id")

    p_build = sub.add_parser("build", help="Compile .wfcspec/.obj sources -> .wfcb")
    p_build.add_argument("mod_id", nargs="?", default="all")

    p_val = sub.add_parser("validate", help="Validate all mod JSONs, donor .xxx, and .wfcb binaries")
    p_val.add_argument("mod_id", nargs="?", default="all")

    sub.add_parser("list", help="List installed mods and cooked custom maps")

    p_inst = sub.add_parser("install-xxx", help="Install a cooked UE3 .xxx map into TransGame/CookedPC/CustomMaps")
    p_inst.add_argument("xxx_file")

    args = ap.parse_args()
    root = find_game_root()
    mods_dir = root / "Mods"

    if args.cmd == "init":
        init_mod(mods_dir, args.mod_id)
    elif args.cmd == "build":
        total = 0
        for mdir in sorted(p for p in mods_dir.iterdir() if p.is_dir()):
            if args.mod_id != "all" and mdir.name.lower() != args.mod_id.lower():
                continue
            total += build_mod(mdir)
        print(f"Done. Built {total} WFCB assets.")
    elif args.cmd == "validate":
        sys.exit(0 if validate_all(mods_dir, root, args.mod_id) else 1)
    elif args.cmd == "list":
        validate_all(mods_dir, root, "all")
        cdir = root / "TransGame" / "CookedPC" / "CustomMaps"
        if cdir.is_dir():
            print("=== CustomMaps (.xxx) ===")
            for f in sorted(cdir.glob("*.xxx")):
                print(" ", f.name)
    elif args.cmd == "install-xxx":
        src = Path(args.xxx_file).resolve()
        dst_dir = root / "TransGame" / "CookedPC" / "CustomMaps"
        dst_dir.mkdir(parents=True, exist_ok=True)
        shutil.copy2(src, dst_dir / src.name)
        print(f"[INSTALLED] {src.name} -> {dst_dir}")


if __name__ == "__main__":
    main()
