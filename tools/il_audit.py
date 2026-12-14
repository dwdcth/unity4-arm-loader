#!/usr/bin/env python3
"""il_audit.py -- read-only IL audit for a Unity Mono Assembly-CSharp.dll.

Two modes (consolidated from the porting workflow's scan + dump tools):

  il_audit.py --scan  Assembly-CSharp.dll
    1. every type that implements OnRenderImage (all image effects)
    2. every call site of frame-rate / quality / camera icalls:
       set_targetFrameRate, set_vSyncCount, SetQualityLevel,
       set_antiAliasing, set_shadowDistance, set_farClipPlane,
       set_renderingPath, set_depthTextureMode, RenderSettings::set_fog*,
       set_lodBias
    3. type-name sweep for shadow / water / fog / camera-controller classes
    4. IL window around each set_targetFrameRate call (what value loads)

  il_audit.py --dump Assembly-CSharp.dll [Type.Method ...]
    dump full IL of the listed methods.

Requires: dnfile + dncil (pip install dnfile dncil). Read-only -- the
file is never modified.

Usage: python3 tools/il_audit.py [--scan|--dump] <Assembly-CSharp.dll> [...]
"""
import sys

import dnfile
from dncil.cil.body import CilMethodBody
from dncil.cil.error import MethodBodyFormatError
from dncil.cil.body.reader import CilMethodBodyReaderBase


class DnfileReader(CilMethodBodyReaderBase):
    """Read method-body bytes straight out of the mapped PE via RVA cursor."""

    def __init__(self, pe, rva):
        self.pe = pe
        self.rva = rva

    def read(self, n):
        data = self.pe.get_data(self.rva, n)
        if not data:
            raise EOFError(f"short read at rva {self.rva:#x}")
        self.rva += n
        return data

    def tell(self):
        return self.rva

    def seek(self, rva):
        self.rva = rva

DLL = sys.argv[1] if len(sys.argv) > 1 else "dll/Assembly-CSharp.dll"
DEBUG_ERRS = "--debug" in sys.argv

INTERESTING = {
    "set_targetFrameRate", "get_targetFrameRate",
    "set_vSyncCount", "SetQualityLevel", "set_antiAliasing",
    "set_shadowDistance", "set_farClipPlane", "set_renderingPath",
    "set_actualRenderingPath", "set_depthTextureMode",
    "set_lodBias", "set_pixelLightCount",
    "set_fog", "set_fogDensity", "set_fogStartDistance", "set_fogEndDistance",
    "set_realtimeLightmaps",  # typo guard; harmless if absent
}

pe = dnfile.dnPE(DLL)

# ---- token -> "Ns.Type" resolver for MemberRef/MethodDef operands ----
def row_type_name(cls_row):
    for attr in ("TypeNamespace",):
        ns = getattr(cls_row, attr, "") or ""
    nm = getattr(cls_row, "TypeName", None) or getattr(cls_row, "Name", "") or "?"
    return f"{ns}.{nm}" if ns else nm

mdtables = pe.net.mdtables
memberref_rows = mdtables.MemberRef.rows
methoddef_rows = mdtables.MethodDef.rows

def resolve_memberref(rid):
    try:
        row = memberref_rows[rid - 1]
    except Exception:
        return None
    name = row.Name or "?"
    cls = row.Class
    cls_row = getattr(cls, "row", None) if cls is not None else None
    if cls_row is None:
        cls_row = cls
    tname = "?"
    if cls_row is not None:
        tname = row_type_name(cls_row)
    return f"{tname}::{name}"

def resolve_token(tok_val):
    table = (tok_val >> 24) & 0xFF
    rid = tok_val & 0xFFFFFF
    try:
        if table == 0x0A:
            return resolve_memberref(rid)
        if table == 0x06:
            row = methoddef_rows[rid - 1]
            return f"<MethodDef>::{row.Name}"
    except Exception:
        return None
    return None

# ---- 1. OnRenderImage implementors + type-name sweep ----
typedefs = mdtables.TypeDef.rows
on_render = []
shadow_like = []
for t in typedefs:
    tname = f"{t.TypeNamespace}.{t.TypeName}" if t.TypeNamespace else t.TypeName
    for m in getattr(t, "MethodList", []) or []:
        mrow = getattr(m, "row", None)
        if mrow is not None and mrow.Name == "OnRenderImage":
            on_render.append(tname)
            break
    low = tname.lower()
    if any(k in low for k in ("shadow", "water", "fog", "lod", "bloom",
                              "blur", "ssao", "doft", "depthoffield",
                              "vignett", "colorgrad", "tonemap", "antialias")):
        shadow_like.append(tname)

print("=== OnRenderImage implementors (%d) ===" % len(on_render))
for n in on_render:
    print("  ", n)

print("\n=== shadow/water/fog/postfx-like type names (%d) ===" % len(shadow_like))
for n in shadow_like:
    print("  ", n)

# ---- 2. call-site sweep over every method body ----
hits = []
fr_windows = []
n_bodies = 0
for ti, t in enumerate(typedefs):
    tname = f"{t.TypeNamespace}.{t.TypeName}" if t.TypeNamespace else t.TypeName
    for m in getattr(t, "MethodList", []) or []:
        mrow = getattr(m, "row", None)
        if mrow is None or not getattr(mrow, "Rva", 0):
            continue
        try:
            body = CilMethodBody(DnfileReader(pe, mrow.Rva))
        except (MethodBodyFormatError, EOFError) as e:
            if DEBUG_ERRS:
                print(f"  !! body error {tname}.{mrow.Name}: {e}")
            continue
        except Exception as e:  # noqa: BLE001 - one-off audit tool
            if DEBUG_ERRS:
                print(f"  !! body error {tname}.{mrow.Name}: {type(e).__name__} {e}")
            continue
        n_bodies += 1
        insns = body.instructions
        for i, ins in enumerate(insns):
            op = ins.opcode.name
            if not (op == "call" or op == "callvirt"):
                continue
            operand = ins.operand
            tok_val = getattr(operand, "value", None)
            if tok_val is None or not isinstance(tok_val, int):
                continue
            target = resolve_token(tok_val)
            if not target:
                continue
            mname = target.split("::")[-1]
            if "::set_targetFrameRate" in target:
                ctx = []
                for p in insns[max(0, i - 6):i + 2]:
                    po = p.operand
                    pv = getattr(po, "value", None)
                    if pv is not None and isinstance(pv, int):
                        ctx.append(f"{p.opcode.name} 0x{pv:x}")
                    else:
                        ctx.append(p.opcode.name)
                fr_windows.append((tname, mrow.Name, " ; ".join(ctx)))
            if mname in INTERESTING and target.startswith("UnityEngine."):
                hits.append((target, tname, mrow.Name))

print("\n=== icall call sites of interest (%d) ===" % len(hits))
agg = {}
for target, tname, meth in hits:
    agg.setdefault(target, []).append(f"{tname}.{meth}")
for target in sorted(agg):
    print(f"  {target}  x{len(agg[target])}")
    for site in sorted(set(agg[target])):
        print(f"      {site}")

print("\n=== set_targetFrameRate IL windows (%d) ===" % len(fr_windows))
for tname, meth, ctx in fr_windows:
    print(f"  {tname}.{meth}: {ctx}")

print(f"\n(parsed {n_bodies} method bodies)")


import sys

import dnfile
from dncil.cil.body import CilMethodBody
from dncil.cil.body.reader import CilMethodBodyReaderBase
from dncil.cil.error import MethodBodyFormatError

DLL = sys.argv[1] if len(sys.argv) > 1 else "dll/Assembly-CSharp.dll"
WANT_TYPES = {"MaxFPS", "cFPSConsole", "UISystem"}
WANT_IL = {
    ("MaxFPS", ".ctor"), ("MaxFPS", "OnEnable"), ("MaxFPS", "Awake"),
    ("MaxFPS", "Start"), ("MaxFPS", "Update"),
    ("cFPSConsole", ".ctor"), ("cFPSConsole", "Start"), ("cFPSConsole", "Update"),
    ("UISystem", "ReadSettingIni"), ("UISystem", "ChangeSettingValue"),
    ("UISystem", "Awake"), ("UISystem", "Start"),
}


class DnfileReader(CilMethodBodyReaderBase):
    def __init__(self, pe, rva):
        self.pe = pe
        self.rva = rva

    def read(self, n):
        data = self.pe.get_data(self.rva, n)
        if not data:
            raise EOFError(f"short read at rva {self.rva:#x}")
        self.rva += n
        return data

    def tell(self):
        return self.rva

    def seek(self, rva):
        self.rva = rva


pe = dnfile.dnPE(DLL)
md = pe.net.mdtables

memberrefs = md.MemberRef.rows
fieldrefs = md.Field.rows


def fmt_operand(ins):
    o = ins.operand
    if o is None:
        return ""
    v = getattr(o, "value", None)
    if isinstance(v, int):
        tv, rid = (v >> 24) & 0xFF, v & 0xFFFFFF
        try:
            if tv == 0x0A:
                r = memberrefs[rid - 1]
                cls = getattr(r.Class, "row", r.Class) if r.Class else None
                nm = "?"
                if cls is not None:
                    ns = getattr(cls, "TypeNamespace", "") or ""
                    tn = getattr(cls, "TypeName", "") or getattr(cls, "Name", "") or "?"
                    nm = f"{ns}.{tn}" if ns else tn
                return f"{nm}::{r.Name}"
            if tv == 0x04:
                r = fieldrefs[rid - 1]
                return f"field:{r.Name}"
            if tv == 0x70:
                return f'"{o.value}"' if isinstance(o.value, str) else f"str:{v}"
        except Exception:
            pass
        return hex(v)
    if isinstance(v := getattr(o, "value", None), str):
        return f'"{v}"'
    return str(o)


typedefs = md.TypeDef.rows
for t in typedefs:
    tname = str(t.TypeName)
    if tname not in WANT_TYPES:
        continue
    print(f"\n########## {t.TypeNamespace}.{tname} ##########")
    for f in getattr(t, "FieldList", []) or []:
        frow = getattr(f, "row", None)
        if frow is not None:
            print(f"  field: {frow.Name}")
    for m in getattr(t, "MethodList", []) or []:
        mrow = getattr(m, "row", None)
        if mrow is None:
            continue
        want = (tname, str(mrow.Name)) in WANT_IL
        if not want:
            continue
        print(f"\n  --- {tname}.{mrow.Name} (rva {mrow.Rva:#x}) ---")
        if not mrow.Rva:
            print("    <no body>")
            continue
        try:
            body = CilMethodBody(DnfileReader(pe, mrow.Rva))
        except (MethodBodyFormatError, EOFError) as e:
            print(f"    !! {e}")
            continue
        for ins in body.instructions:
            print(f"    {ins.opcode.name:<14} {fmt_operand(ins)}")
