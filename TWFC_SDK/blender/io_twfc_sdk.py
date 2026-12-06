bl_info = {
    "name": "TWFC-VR Multiplayer Modding SDK",
    "author": "TWFC-VR Community SDK",
    "version": (1, 0, 0),
    "blender": (3, 0, 0),
    "location": "View3D > Sidebar (N) > TWFC SDK & File > Export",
    "description": "Export Blender scenes & bone armor attachments to TWFC-VR .wfcb / .wfcmap / .wfcchar",
    "category": "Import-Export",
}

import json
import math
import os
import struct
import bpy
from bpy.props import BoolProperty, EnumProperty, FloatProperty, StringProperty
from bpy_extras.io_utils import ExportHelper

WFCB_MAGIC = 0x42434657
WFCB_VERSION = 1

SUB_EMISSIVE = 1 << 0
SUB_DOUBLE_SIDED = 1 << 1
SUB_ADDITIVE = 1 << 2

COL_SOLID = 1 << 0
COL_FLOOR = 1 << 2

MARKER_PREFIXES = [
    ("SPAWN_FFA", 1),
    ("SPAWN_AUTOBOT", 2),
    ("SPAWN_DECEPTICON", 3),
    ("SPAWN_BOSS", 4),
    ("JUMPPAD", 5),
    ("PICKUP_HEALTH", 6),
    ("PICKUP_AMMO", 7),
]


def bl_to_ue_pos(co, scale):
    # Blender: +X Right, +Y Forward, +Z Up  ->  UE3: +X Forward, +Y Right, +Z Up
    return (co.y * scale, co.x * scale, co.z * scale)


def bl_to_ue_dir(v):
    ln = math.sqrt(v.x * v.x + v.y * v.y + v.z * v.z)
    if ln < 1e-8:
        return (0.0, 0.0, 1.0)
    return (v.y / ln, v.x / ln, v.z / ln)


def pack_bgra(r, g, b, a=1.0):
    ri = max(0, min(255, int(round(r * 255.0))))
    gi = max(0, min(255, int(round(g * 255.0))))
    bi = max(0, min(255, int(round(b * 255.0))))
    ai = max(0, min(255, int(round(a * 255.0))))
    return (ai << 24) | (ri << 16) | (gi << 8) | bi


def extract_material_info(mat, textures, tex_lookup):
    base_col = [0.85, 0.85, 0.85, 1.0]
    emissive = 0.0
    flags = SUB_DOUBLE_SIDED
    tex_idx = -1

    if mat:
        u_name = mat.name.upper()
        if "EMISSIVE" in u_name or "GLOW" in u_name or "NEON" in u_name:
            emissive = 2.4
            flags |= SUB_EMISSIVE
        if "ADD" in u_name:
            flags |= SUB_ADDITIVE

        if mat.use_nodes and mat.node_tree:
            for node in mat.node_tree.nodes:
                if node.type == "BSDF_PRINCIPLED":
                    bc = node.inputs.get("Base Color")
                    if bc and not bc.is_linked:
                        c = bc.default_value
                        base_col = [c[0], c[1], c[2], c[3]]
                    em_in = node.inputs.get("Emission Color") or node.inputs.get("Emission")
                    em_str = node.inputs.get("Emission Strength")
                    if em_str and em_str.default_value > 0.25:
                        emissive = max(emissive, float(em_str.default_value))
                        flags |= SUB_EMISSIVE
                        if em_in and not em_in.is_linked and sum(em_in.default_value[:3]) > 0.05:
                            c = em_in.default_value
                            base_col = [c[0], c[1], c[2], 1.0]
                elif node.type == "EMISSION":
                    str_in = node.inputs.get("Strength")
                    col_in = node.inputs.get("Color")
                    emissive = max(emissive, float(str_in.default_value if str_in else 2.0))
                    flags |= SUB_EMISSIVE
                    if col_in and not col_in.is_linked:
                        c = col_in.default_value
                        base_col = [c[0], c[1], c[2], 1.0]
                elif node.type == "TEX_IMAGE" and node.image and node.image.size[0] > 0:
                    img = node.image
                    key = img.name
                    if key in tex_lookup:
                        tex_idx = tex_lookup[key]
                    else:
                        w, h = img.size[0], img.size[1]
                        # Blender pixels are bottom-to-top float RGBA -> flip to top-to-bottom 8-bit
                        px = list(img.pixels[:])
                        buf = bytearray(w * h * 4)
                        for y in range(h):
                            src_y = h - 1 - y
                            for x in range(w):
                                si = (src_y * w + x) * 4
                                di = (y * w + x) * 4
                                buf[di] = max(0, min(255, int(px[si] * 255.0)))
                                buf[di + 1] = max(0, min(255, int(px[si + 1] * 255.0)))
                                buf[di + 2] = max(0, min(255, int(px[si + 2] * 255.0)))
                                buf[di + 3] = max(0, min(255, int(px[si + 3] * 255.0)))
                        tex_idx = len(textures)
                        textures.append((img.name[:31], w, h, bytes(buf)))
                        tex_lookup[key] = tex_idx

    return base_col, emissive, flags, tex_idx


def export_scene_wfcb(context, wfcb_path, scale=50.0, is_char_attach=False, default_bone="b_Head", only_selected=False):
    depsgraph = context.evaluated_depsgraph_get()
    objs = context.selected_objects if only_selected else context.scene.objects

    textures = []
    tex_lookup = {}
    submeshes = []
    boxes = []
    tris = []
    markers = []
    bmin = [1e9, 1e9, 1e9]
    bmax = [-1e9, -1e9, -1e9]

    def expand(p):
        for i in range(3):
            bmin[i] = min(bmin[i], p[i])
            bmax[i] = max(bmax[i], p[i])

    for obj in objs:
        if obj.hide_viewport or obj.hide_render:
            continue
        name = obj.name
        up = name.upper()
        mw = obj.matrix_world

        # 1) Markers (Empties or Meshes named SPAWN_*, JUMPPAD_*, PICKUP_*)
        mk_kind = None
        for prefix, kid in MARKER_PREFIXES:
            if up.startswith(prefix):
                mk_kind = kid
                break
        if mk_kind is not None:
            pos = bl_to_ue_pos(mw.translation, scale)
            fwd = bl_to_ue_dir(mw.to_3x3() @ mathutils_vec((0.0, 1.0, 0.0)))
            if mk_kind == 5:
                fwd = bl_to_ue_dir(mw.to_3x3() @ mathutils_vec((0.0, 0.0, 1.0)))
            rad = max(obj.empty_display_size * scale, max(obj.dimensions.x, obj.dimensions.y) * 0.5 * scale, 85.0)
            param = float(obj.get("twfc_param", 1100.0 if mk_kind == 5 else 300.0))
            markers.append((mk_kind, pos, fwd, rad, param, name[:31]))
            expand(pos)
            continue

        # 2) OBB Box Colliders (COL_BOX_*)
        if up.startswith("COL_BOX"):
            center = bl_to_ue_pos(mw.translation, scale)
            sc = obj.matrix_world.to_scale()
            dims = obj.dimensions
            he = (max(2.0, abs(dims.y) * 0.5 * scale), max(2.0, abs(dims.x) * 0.5 * scale), max(2.0, abs(dims.z) * 0.5 * scale))
            rm = mw.to_3x3().normalized()
            ax0 = bl_to_ue_dir(rm.col[1])  # Blender +Y -> UE +X
            ax1 = bl_to_ue_dir(rm.col[0])  # Blender +X -> UE +Y
            ax2 = bl_to_ue_dir(rm.col[2])  # Blender +Z -> UE +Z
            boxes.append((center, he, (ax0, ax1, ax2), COL_SOLID | COL_FLOOR))
            expand(center)
            continue

        if obj.type != "MESH":
            continue

        ev = obj.evaluated_get(depsgraph)
        mesh = ev.to_mesh()
        mesh.calc_loop_triangles()
        uv_layer = mesh.uv_layers.active.data if mesh.uv_layers.active else None

        # 3) Triangle Mesh Colliders (COL_MESH_*)
        if up.startswith("COL_MESH"):
            for tri in mesh.loop_triangles:
                pts = [bl_to_ue_pos(mw @ mesh.vertices[vi].co, scale) for vi in tri.vertices]
                wn = bl_to_ue_dir((mw.to_3x3().inverted().transposed() @ tri.normal).normalized())
                tris.append((pts[0], pts[1], pts[2], wn))
                for p in pts:
                    expand(p)
            ev.to_mesh_clear()
            continue

        # 4) Visual Geometry Submeshes (split by material slot)
        bone_name = ""
        if is_char_attach:
            bone_name = obj.get("twfc_bone", "")
            if not bone_name and up.startswith("ATTACH_"):
                rest = name[7:]
                ps = rest.split("_")
                bone_name = (ps[0] + "_" + ps[1]) if (len(ps) >= 2 and ps[0].lower() == "b") else ps[0]
            if not bone_name:
                bone_name = default_bone

        by_mat = {}
        nmat = mw.to_3x3().inverted().transposed()
        for tri in mesh.loop_triangles:
            by_mat.setdefault(tri.material_index, []).append(tri)

        for mi, tri_list in by_mat.items():
            mat = obj.material_slots[mi].material if mi < len(obj.material_slots) else None
            bcol, em, sflags, tidx = extract_material_info(mat, textures, tex_lookup)
            bgra = pack_bgra(bcol[0], bcol[1], bcol[2], bcol[3])
            verts = []
            inds = []
            for tri in tri_list:
                for loop_idx in tri.loops:
                    loop = mesh.loops[loop_idx]
                    vco = mw @ mesh.vertices[loop.vertex_index].co
                    vn = (nmat @ mesh.vertices[loop.vertex_index].normal).normalized()
                    p_ue = bl_to_ue_pos(vco, scale)
                    n_ue = bl_to_ue_dir(vn)
                    if uv_layer:
                        uv = uv_layer[loop_idx].uv
                        uv_d3d = (float(uv.x), float(1.0 - uv.y))
                    else:
                        uv_d3d = (0.0, 0.0)
                    expand(p_ue)
                    verts.append((p_ue[0], p_ue[1], p_ue[2], n_ue[0], n_ue[1], n_ue[2], uv_d3d[0], uv_d3d[1], bgra))
                    inds.append(len(verts) - 1)
            if verts:
                submeshes.append((f"{name}_{mi}"[:31], bone_name[:31], tidx, sflags, (1.0, 1.0, 1.0, 1.0), em, verts, inds))

        ev.to_mesh_clear()

    if bmin[0] > bmax[0]:
        bmin = [0.0, 0.0, 0.0]
        bmax = [0.0, 0.0, 0.0]

    os.makedirs(os.path.dirname(os.path.abspath(wfcb_path)), exist_ok=True)
    with open(wfcb_path, "wb") as f:
        f.write(struct.pack(
            "<8I6f2f",
            WFCB_MAGIC, WFCB_VERSION,
            len(textures), len(submeshes), len(boxes), len(tris), len(markers), 0,
            bmin[0], bmin[1], bmin[2], bmax[0], bmax[1], bmax[2], 0.0, 0.0,
        ))
        for tname, tw, th, rgba in textures:
            f.write(struct.pack("<2I32s", tw, th, tname.encode("utf-8", errors="ignore")[:31]))
            f.write(rgba)
        for sname, sbone, tidx, sflags, cr, em, verts, inds in submeshes:
            f.write(struct.pack(
                "<32s32siI5f2I",
                sname.encode("utf-8", errors="ignore")[:31],
                sbone.encode("utf-8", errors="ignore")[:31],
                tidx, sflags, cr[0], cr[1], cr[2], cr[3], em, len(verts), len(inds),
            ))
            for v in verts:
                f.write(struct.pack("<8fI", *v))
            if inds:
                f.write(struct.pack(f"<{len(inds)}I", *inds))
        for ctr, he, (a0, a1, a2), cflags in boxes:
            f.write(struct.pack("<3f3f9fI", *ctr, *he, *a0, *a1, *a2, cflags))
        for pa, pb, pc, pn in tris:
            f.write(struct.pack("<12f", *pa, *pb, *pc, *pn))
        for mk, pos, fwd, rad, param, mname in markers:
            f.write(struct.pack("<I3f3f2f32s", mk, *pos, *fwd, rad, param, mname.encode("utf-8", errors="ignore")[:31]))

    return len(submeshes), len(boxes) + len(tris), len(markers)


def mathutils_vec(xyz):
    import mathutils
    return mathutils.Vector(xyz)


class TWFC_OT_AddMarker(bpy.types.Operator):
    bl_idname = "twfc.add_marker"
    bl_label = "Add TWFC SDK Object"
    kind: StringProperty(default="SPAWN_AUTOBOT")

    def execute(self, context):
        k = self.kind
        if k.startswith("COL_BOX"):
            bpy.ops.mesh.primitive_cube_add(size=2.0, location=context.scene.cursor.location)
            obj = context.active_object
            obj.name = k
            obj.display_type = "WIRE"
        else:
            bpy.ops.object.empty_add(type="SINGLE_ARROW", radius=1.2, location=context.scene.cursor.location)
            obj = context.active_object
            obj.name = k
            obj["twfc_param"] = 1100.0 if k.startswith("JUMPPAD") else 300.0
        return {"FINISHED"}


class TWFC_OT_ExportMap(bpy.types.Operator, ExportHelper):
    bl_idname = "export_scene.twfc_wfcmap"
    bl_label = "Export TWFC Map (.wfcmap + .wfcb)"
    filename_ext = ".wfcmap"
    filter_glob: StringProperty(default="*.wfcmap", options={"HIDDEN"})

    scale: FloatProperty(name="Scale (UU per Meter)", default=50.0, min=1.0, max=500.0)
    donor_pkg: StringProperty(name="Donor Package (.xxx)", default="MP_ORB_Debris_BASE_m")
    spawn_z: FloatProperty(name="World Offset Z (UU)", default=22000.0)
    only_selected: BoolProperty(name="Selected Only", default=False)

    def execute(self, context):
        out_json = self.filepath
        stem = os.path.splitext(os.path.basename(out_json))[0]
        wfcb_path = os.path.splitext(out_json)[0] + ".wfcb"
        sm, col, mk = export_scene_wfcb(context, wfcb_path, scale=self.scale, is_char_attach=False, only_selected=self.only_selected)
        meta = {
            "id": stem,
            "name": stem.replace("_", " ").title(),
            "name_ru": stem.replace("_", " ").title(),
            "donor_pkg": self.donor_pkg,
            "wfcb": f"maps/{stem}.wfcb",
            "spawn_offset": [0.0, 0.0, float(self.spawn_z)],
            "tdm": True,
            "dm": True,
            "boss": True,
        }
        with open(out_json, "w", encoding="utf-8") as f:
            json.dump(meta, f, indent=2, ensure_ascii=False)
        self.report({"INFO"}, f"Exported TWFC map: sub={sm}, col={col}, markers={mk}")
        return {"FINISHED"}


class TWFC_OT_ExportChar(bpy.types.Operator, ExportHelper):
    bl_idname = "export_scene.twfc_wfcchar"
    bl_label = "Export TWFC Character (.wfcchar + .wfcb)"
    filename_ext = ".wfcchar"
    filter_glob: StringProperty(default="*.wfcchar", options={"HIDDEN"})

    scale: FloatProperty(name="Scale (UU per Meter)", default=50.0, min=1.0, max=500.0)
    attach_bone: StringProperty(name="Default Bone", default="b_Head")
    only_selected: BoolProperty(name="Selected Only", default=False)

    def execute(self, context):
        out_json = self.filepath
        stem = os.path.splitext(os.path.basename(out_json))[0]
        wfcb_path = os.path.splitext(out_json)[0] + ".wfcb"
        sm, _, _ = export_scene_wfcb(context, wfcb_path, scale=self.scale, is_char_attach=True,
                                     default_bone=self.attach_bone, only_selected=self.only_selected)
        meta = {
            "id": stem,
            "name": stem.replace("_", " ").title(),
            "name_ru": stem.replace("_", " ").title(),
            "base_chassis": "Leader",
            "attachment_wfcb": f"chars/{stem}.wfcb",
            "attach_bone": self.attach_bone,
            "primary_rgb": "#3898FF",
            "secondary_rgb": "#D82820",
            "energon_rgb": "#48E4FF",
            "scale": 1.0,
            "health_scale": 1.15,
            "speed_scale": 1.08,
            "damage_scale": 1.1,
        }
        with open(out_json, "w", encoding="utf-8") as f:
            json.dump(meta, f, indent=2, ensure_ascii=False)
        self.report({"INFO"}, f"Exported TWFC char attachment: sub={sm} (bone={self.attach_bone})")
        return {"FINISHED"}


class TWFC_PT_SidebarPanel(bpy.types.Panel):
    bl_label = "TWFC-VR Modding SDK"
    bl_idname = "TWFC_PT_sidebar"
    bl_space_type = "VIEW_3D"
    bl_region_type = "UI"
    bl_category = "TWFC SDK"

    def draw(self, context):
        layout = self.layout
        layout.label(text="Scale: 1 Blender m = 50 UU")
        col = layout.column(align=True)
        col.operator("twfc.add_marker", text="+ Autobot Spawn", icon="EMPTY_AXIS").kind = "SPAWN_AUTOBOT_01"
        col.operator("twfc.add_marker", text="+ Decepticon Spawn", icon="EMPTY_AXIS").kind = "SPAWN_DECEPTICON_01"
        col.operator("twfc.add_marker", text="+ FFA Spawn", icon="EMPTY_AXIS").kind = "SPAWN_FFA_01"
        col.operator("twfc.add_marker", text="+ Jump Pad", icon="SORT_DESC").kind = "JUMPPAD_01"
        col.operator("twfc.add_marker", text="+ Health Energon", icon="HEART").kind = "PICKUP_HEALTH_01"
        col.operator("twfc.add_marker", text="+ Box Collider (COL_BOX)", icon="CUBE").kind = "COL_BOX_Wall"
        layout.separator()
        layout.operator("export_scene.twfc_wfcmap", text="Export Map (.wfcmap)", icon="EXPORT")
        layout.operator("export_scene.twfc_wfcchar", text="Export Char Armor (.wfcchar)", icon="ARMATURE_DATA")


def menu_export_map(self, context):
    self.layout.operator(TWFC_OT_ExportMap.bl_idname, text="TWFC-VR Custom Map (.wfcmap + .wfcb)")


def menu_export_char(self, context):
    self.layout.operator(TWFC_OT_ExportChar.bl_idname, text="TWFC-VR Character Armor (.wfcchar + .wfcb)")


CLASSES = (
    TWFC_OT_AddMarker,
    TWFC_OT_ExportMap,
    TWFC_OT_ExportChar,
    TWFC_PT_SidebarPanel,
)


def register():
    for c in CLASSES:
        bpy.utils.register_class(c)
    bpy.types.TOPBAR_MT_file_export.append(menu_export_map)
    bpy.types.TOPBAR_MT_file_export.append(menu_export_char)


def unregister():
    bpy.types.TOPBAR_MT_file_export.remove(menu_export_map)
    bpy.types.TOPBAR_MT_file_export.remove(menu_export_char)
    for c in reversed(CLASSES):
        bpy.utils.unregister_class(c)


if __name__ == "__main__":
    register()
