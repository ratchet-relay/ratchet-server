#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-only
"""Writes the golden files of the rr_protobuf validator into tests/ext_protobuf/testdata/.

Run by hand: python3 -I gen_ratchet_proto_verdicts.py [--no-official]

Files written: <schema>.proto, reject_<name>.proto, verdicts.txt, limits, and with the official
tools also <schema>.desc. The C tests only read them. Nothing here runs at build or run time.

The expected verdict of each byte string comes from walk(), a second implementation of the strict
rules (extension-schema.md "Validation on publish"), written in Python from the model of the
schema, not from the C code. The official Protobuf library cross-checks the cases where its
answer is the same as ours: it must accept every OK case and refuse every invalid UTF-8 case. It
needs protoc on the PATH and the pinned Python package; --no-official skips that check.
"""

import os
import random
import subprocess
import sys

PINNED_PROTOBUF = "5.29.3"

OUT = os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..", "..", "..", "tests", "ext_protobuf",
    "testdata")

LIMITS = [
    ("MAX_FIELD_NUMBER", 2047),
    ("MAX_FIELDS", 128),
    ("MAX_ONEOFS", 16),
    ("MAX_ENUM_VALUES", 256),
    ("MAX_ENUM_NUMBER", 65535),
    ("MAX_NEST", 16),
    ("MAX_MESSAGES", 256),
    ("MAX_ENUMS", 128),
    ("MAX_BUNDLE_FILES", 32),
    ("MAX_BUNDLE_BYTES", 256 * 1024),
    ("MAX_NAME_BYTES", 255),
    ("MAX_NAME_PARTS", 16),
    ("MAX_VERSIONS", 16),
]

MAX_NEST = 16
MAX_ENUM_NUMBER = 65535

WIRE = {
    "double": 1, "float": 5, "int32": 0, "int64": 0, "uint32": 0, "uint64": 0, "sint32": 0,
    "sint64": 0, "fixed32": 5, "fixed64": 1, "sfixed32": 5, "sfixed64": 1, "bool": 0,
    "string": 2, "bytes": 2, "enum": 0, "msg": 2,
}
FIXED_SIZE = {1: 8, 5: 4}


class F:
    """A field. typ is a scalar name, "enum:Name", "msg:Name" or ("map", key, value)."""

    def __init__(self, name, num, typ, rep=False, opt=False, oneof=None):
        self.name, self.num, self.typ = name, num, typ
        self.opt, self.oneof = opt, oneof
        self.is_map = isinstance(typ, tuple)
        self.rep = rep or self.is_map
        self.kind = "msg" if self.is_map else typ.split(":")[0] if ":" in typ else typ
        self.target = None


def schema(name, package, root, enums, msgs):
    return {"name": name, "package": package, "root": root, "enums": enums, "msgs": msgs}


SCHEMAS = [
    schema("order", "t", "Order", {"Status": [("UNKNOWN", 0), ("OK", 2), ("DONE", 1)]}, [
        ("Order", [
            F("id", 1, "string"),
            F("items", 3, "msg:Item", rep=True),
            F("status", 4, "enum:Status", opt=True),
            F("counts", 8, ("map", "string", "int64")),
            F("by_id", 9, ("map", "int32", "msg:Item")),
            F("card", 10, "string", oneof="pay"),
            F("voucher", 11, "int32", oneof="pay"),
            F("inner", 13, "msg:Inner"),
        ]),
        ("Inner", [F("b", 1, "bytes")]),
        ("Item", [F("sku", 1, "bytes"), F("price", 2, "double")]),
    ]),
    schema("scalars", "t", "Scalars", {"Status": [("UNKNOWN", 0), ("OK", 2), ("DONE", 1)]}, [
        ("Scalars", [
            F("i32", 1, "int32"), F("i64", 2, "int64"), F("u32", 3, "uint32"),
            F("u64", 4, "uint64"), F("s32", 5, "sint32"), F("s64", 6, "sint64"),
            F("f32", 7, "fixed32"), F("f64", 8, "fixed64"), F("sf32", 9, "sfixed32"),
            F("sf64", 10, "sfixed64"), F("b", 11, "bool"), F("fl", 12, "float"),
            F("d", 13, "double"), F("s", 14, "string"), F("by", 15, "bytes"),
            F("e", 16, "enum:Status"), F("ri", 17, "int32", rep=True),
            F("rf", 18, "fixed32", rep=True), F("re", 19, "enum:Status", rep=True),
            F("rs", 20, "string", rep=True), F("rd", 21, "double", rep=True),
            F("mid", 300, "int32"), F("far", 2000, "int32"),
        ]),
    ]),
    schema("node", "t", "Node", {}, [("Node", [F("next", 1, "msg:Node")])]),
    schema("wide", "t", "Wide", {},
           [("Wide", [F("f%d" % n, n, "int32") for n in range(1, 129)])]),
]


def evolve(version):
    """One of the three versions of a schema that grows: reserved numbers, a new enum value, a
    renamed nested type, a renamed root."""
    root = "Rec" if version == 3 else "Root"
    part = "Part" if version == 3 else "Sub"
    kind = [("ZERO", 0), ("A", 1)] + ([("B", 2)] if version >= 2 else []) + (
        [("C", 3)] if version == 3 else [])
    root_fields = [F("id", 1, "string")]

    if version == 1:
        root_fields.append(F("name", 2, "string"))

    root_fields += [F("kind", 3, "enum:Kind"), F("sub", 4, "msg:" + part),
                    F("tags", 5, "int32", rep=True)]

    if version == 2:
        root_fields.append(F("note", 6, "string"))

    if version == 3:
        root_fields.append(F("extra", 7, "int64"))

    part_fields = [F("x", 1, "int32")]

    if version >= 2:
        part_fields.append(F("y", 2, "string"))

    if version == 3:
        part_fields.append(F("z", 3, "bool"))

    sc = schema("evolve_v%d" % version, "t", root, {"Kind": kind},
                [(root, root_fields), (part, part_fields)])

    if version >= 2:
        sc["reserved"] = {root: "2, 6" if version == 3 else "2"}

    return sc


EVOLVE = [evolve(1), evolve(2), evolve(3)]


def type_text(t):
    if isinstance(t, tuple):
        return "map<%s, %s>" % (type_text(t[1]), type_text(t[2]))
    return t.split(":", 1)[1] if ":" in t else t


def proto_text(sc):
    out = ['syntax = "proto3";', "package %s;" % sc["package"], ""]

    for name, values in sc["enums"].items():
        out.append("enum %s { %s }" % (name, " ".join("%s = %d;" % v for v in values)))

    for name, fields in sc["msgs"]:
        out.append("message %s {" % name)
        groups = {}

        if name in sc.get("reserved", {}):
            out.append("  reserved %s;" % sc["reserved"][name])

        for f in fields:
            if f.oneof is not None:
                groups.setdefault(f.oneof, []).append(f)
                continue

            label = "repeated " if f.rep and not f.is_map else "optional " if f.opt else ""
            out.append("  %s%s %s = %d;" % (label, type_text(f.typ), f.name, f.num))

        for g, members in groups.items():
            out.append("  oneof %s { %s }" % (
                g, " ".join("%s %s = %d;" % (type_text(m.typ), m.name, m.num) for m in members)))

        out.append("}")

    return "\n".join(out) + "\n"


class Stop(Exception):
    def __init__(self, code, field, path):
        Exception.__init__(self)
        self.code, self.field, self.path = code, field, tuple(path)


def read_varint(data, pos, end):
    v = 0

    for i in range(10):
        if pos >= end:
            return None

        b = data[pos]
        pos += 1

        if i == 9 and b > 1:
            return None

        v |= (b & 0x7F) << (7 * i)

        if b < 0x80:
            return v, pos

    return None


class Walker:
    """The strict rules, from the model. The same order of checks as the C validator."""

    def __init__(self, sc):
        self.enums = {n: {num for _, num in vals} for n, vals in sc["enums"].items()}
        self.msgs = {}
        self.root = sc["root"]
        entries = []

        for name, fields in sc["msgs"]:
            self.msgs[name] = {f.num: f for f in fields}

            for f in fields:
                if f.is_map:
                    entry = "%s.%s.entry" % (name, f.name)
                    key, value = F("key", 1, f.typ[1]), F("value", 2, f.typ[2])
                    entries.append((entry, {1: key, 2: value}))
                    f.target = entry
                elif f.kind == "msg":
                    f.target = f.typ.split(":")[1]

        for entry, fields in entries:
            self.msgs[entry] = fields

            for f in fields.values():
                if f.kind == "msg":
                    f.target = f.typ.split(":")[1]

    def run(self, data):
        try:
            self.message(self.root, data, 0, len(data), [])
        except Stop as s:
            return s.code, s.field, s.path

        return "OK", 0, ()

    def message(self, name, data, pos, end, path):
        fields = self.msgs[name]
        seen, oneofs = set(), set()

        while pos < end:
            r = read_varint(data, pos, end)

            if r is None:
                raise Stop("MALFORMED", 0, path)

            tag, pos = r

            if tag >> 32 or (tag >> 3) == 0:
                raise Stop("MALFORMED", 0, path)

            num, wt = tag >> 3, tag & 7

            if wt > 5:
                raise Stop("MALFORMED", num, path)

            if wt in (3, 4):
                raise Stop("WIRE_TYPE", num, path)

            f = fields.get(num)

            if f is None:
                raise Stop("UNKNOWN_FIELD", num, path)

            if not f.rep:
                if num in seen:
                    raise Stop("REPEATED_SINGULAR", num, path)

                seen.add(num)

            if f.oneof is not None:
                if f.oneof in oneofs:
                    raise Stop("ONEOF", num, path)

                oneofs.add(f.oneof)

            pos = self.value(f, wt, data, pos, end, path)

    def value(self, f, wt, data, pos, end, path):
        want = WIRE[f.kind]

        if wt == want:
            return self.element(f, data, pos, end, path)

        if wt == 2 and f.rep:
            return self.packed(f, data, pos, end, path)

        raise Stop("WIRE_TYPE", f.num, path)

    def scalar(self, f, v, path):
        k = f.kind

        if k == "int32" and 0x7FFFFFFF < v < 0xFFFFFFFF80000000:
            raise Stop("RANGE", f.num, path)

        if k in ("uint32", "sint32") and v > 0xFFFFFFFF:
            raise Stop("RANGE", f.num, path)

        if k == "bool" and v > 1:
            raise Stop("RANGE", f.num, path)

        if k == "enum" and (v > MAX_ENUM_NUMBER or v not in self.enums[f.typ.split(":")[1]]):
            raise Stop("UNKNOWN_ENUM", f.num, path)

    def element(self, f, data, pos, end, path):
        want = WIRE[f.kind]

        if want == 0:
            r = read_varint(data, pos, end)

            if r is None:
                raise Stop("MALFORMED", f.num, path)

            self.scalar(f, r[0], path)
            return r[1]

        if want in FIXED_SIZE:
            if end - pos < FIXED_SIZE[want]:
                raise Stop("MALFORMED", f.num, path)

            return pos + FIXED_SIZE[want]

        r = read_varint(data, pos, end)

        if r is None or r[0] > end - r[1]:
            raise Stop("MALFORMED", f.num, path)

        n, pos = r

        if f.kind == "msg":
            if len(path) + 1 >= MAX_NEST:
                raise Stop("DEPTH", f.num, path)

            self.message(f.target, data, pos, pos + n, path + [f.num])
        elif f.kind == "string":
            try:
                data[pos:pos + n].decode("utf-8")
            except UnicodeDecodeError:
                raise Stop("UTF8", f.num, path)

        return pos + n

    def packed(self, f, data, pos, end, path):
        r = read_varint(data, pos, end)

        if r is None or r[0] > end - r[1]:
            raise Stop("MALFORMED", f.num, path)

        n, pos = r
        stop = pos + n
        want = WIRE[f.kind]

        if want in FIXED_SIZE:
            if n % FIXED_SIZE[want]:
                raise Stop("MALFORMED", f.num, path)

            return stop

        while pos < stop:
            r = read_varint(data, pos, stop)

            if r is None:
                raise Stop("MALFORMED", f.num, path)

            self.scalar(f, r[0], path)
            pos = r[1]

        return pos


def varint(v):
    out = bytearray()

    while v >= 0x80:
        out.append((v & 0x7F) | 0x80)
        v >>= 7

    out.append(v)
    return bytes(out)


def tag(num, wt):
    return varint((num << 3) | wt)


def f_vi(num, v):
    return tag(num, 0) + varint(v)


def f_ln(num, b):
    return tag(num, 2) + varint(len(b)) + b


def f_fx(num, size):
    return tag(num, 5 if size == 4 else 1) + bytes(range(1, size + 1))


M64 = (1 << 64) - 1
NEG31 = M64 - (1 << 31) + 1


def nest(levels):
    cur = b""

    for _ in range(levels - 1):
        cur = f_ln(1, cur)

    return cur


def cases_order():
    item = f_ln(1, b"sku") + f_fx(2, 8)
    ent = lambda k, v: f_ln(1, k) + f_vi(2, v)
    full = (f_ln(1, b"id") + f_ln(3, item) + f_ln(3, item) + f_vi(4, 2) + f_ln(8, ent(b"k", 3)) +
            f_ln(9, f_vi(1, 1) + f_ln(2, item)) + f_ln(10, b"card") + f_ln(13, f_ln(1, b"x")))
    return [
        ("empty", b""), ("full", full), ("id", f_ln(1, b"order-1")),
        ("status0", f_vi(4, 0)), ("status1", f_vi(4, 1)), ("status2", f_vi(4, 2)),
        ("status_unknown3", f_vi(4, 3)), ("status_negative", f_vi(4, M64)),
        ("status_65536", f_vi(4, 65536)),
        ("utf8_ok", f_ln(1, "café € \U0001f600".encode())),
        ("utf8_overlong", f_ln(1, b"\xc0\x80")), ("utf8_surrogate", f_ln(1, b"\xed\xa0\x80")),
        ("utf8_truncated", f_ln(1, b"\xe2\x82")), ("utf8_late", f_ln(1, b"a" * 24 + b"\xff")),
        ("utf8_over_max", f_ln(1, b"\xf4\x90\x80\x80")),
        ("items3", f_ln(3, item) * 3), ("dup_id", f_ln(1, b"a") + f_ln(1, b"b")),
        ("oneof_card_voucher", f_ln(10, b"card") + f_vi(11, 5)),
        ("oneof_voucher_card", f_vi(11, 5) + f_ln(10, b"card")),
        ("oneof_voucher", f_vi(11, 5)), ("oneof_same_twice", f_vi(11, 5) + f_vi(11, 6)),
        ("inner", f_ln(13, f_ln(1, b"x"))), ("inner_twice", f_ln(13, b"") * 2),
        ("inner_unknown", f_ln(13, f_vi(5, 1))),
        ("map_two", f_ln(8, ent(b"a", 7)) * 2), ("map_empty_entry", f_ln(8, b"")),
        ("map_unknown", f_ln(8, f_ln(1, b"a") + f_vi(3, 1))),
        ("map_dup_key", f_ln(8, f_ln(1, b"a") + f_ln(1, b"b"))),
        ("map_key_wire", f_ln(8, f_vi(1, 1))), ("map_key_utf8", f_ln(8, f_ln(1, b"\xff"))),
        ("map_value_range", f_ln(8, f_ln(1, b"a") + f_vi(2, 1))),
        ("by_id_ok", f_ln(9, f_vi(1, 5) + f_ln(2, item))),
        ("by_id_bad_value", f_ln(9, f_vi(1, 5) + f_ln(2, f_vi(9, 1)))),
        ("by_id_key_range", f_ln(9, f_vi(1, 1 << 31))),
        ("unknown", f_vi(77, 1)), ("unknown_max", f_vi((1 << 29) - 1, 1)),
        ("group_start", tag(1, 3)), ("group_end", tag(1, 4)), ("wire_type_6", tag(1, 6)),
        ("wire_type_7", tag(1, 7)), ("tag_zero", b"\x00"), ("tag_over_32_bits", varint(1 << 35)),
        ("wrong_wire", f_vi(1, 5)), ("message_as_varint", f_vi(13, 1)),
        ("truncated_length", tag(1, 2) + varint(10) + b"a"), ("length_missing", tag(1, 2)),
        ("price_wire", f_ln(3, f_vi(2, 1))),
    ]


def cases_scalars():
    out = []
    spec = [
        (1, "i32", [0, 0x7FFFFFFF, NEG31, M64], [0x80000000, 0xFFFFFFFF, 1 << 63]),
        (2, "i64", [0, M64], []), (3, "u32", [0, 0xFFFFFFFF], [1 << 32]),
        (4, "u64", [M64], []), (5, "s32", [0, 0xFFFFFFFF], [1 << 32]),
        (6, "s64", [M64], []), (11, "b", [0, 1], [2, 0x100]), (16, "e", [0, 1, 2], [3]),
    ]

    for num, name, good, bad in spec:
        for v in good:
            out.append(("%s_ok_%x" % (name, v), f_vi(num, v)))

        for v in bad:
            out.append(("%s_bad_%x" % (name, v), f_vi(num, v)))

    out += [
        ("fixed_all", f_fx(7, 4) + f_fx(8, 8) + f_fx(9, 4) + f_fx(10, 8) + f_fx(12, 4) +
         f_fx(13, 8)),
        ("fixed32_as_fixed64", f_fx(7, 8)), ("fixed64_as_fixed32", f_fx(8, 4)),
        ("fixed32_short", tag(7, 5) + b"\x01\x02"), ("fixed64_short", tag(8, 1) + b"\x01" * 7),
        ("string", f_ln(14, b"text")), ("bytes_any", f_ln(15, b"\xff\xfe")),
        ("string_bad", f_ln(14, b"\xff")), ("string_len_over", tag(14, 2) + varint(10) + b"a"),
        ("string_as_varint", f_vi(14, 1)), ("bytes_as_fixed", f_fx(15, 4)),
        ("varint_11_bytes", tag(4, 0) + b"\xff" * 10 + b"\x01"),
        ("varint_10th_byte_2", tag(4, 0) + b"\xff" * 9 + b"\x02"),
        ("varint_10_bytes_ok", tag(4, 0) + b"\xff" * 9 + b"\x01"),
        ("varint_truncated", tag(4, 0) + b"\x80"), ("varint_padded", tag(4, 0) + b"\x85\x00"),
        ("tag_truncated", b"\x80"), ("tag_six_bytes", b"\xff" * 5 + b"\x01"),
        ("mid_far", f_vi(300, 1) + f_vi(2000, 1)), ("unknown_301", f_vi(301, 1)),
        ("unknown_2001", f_vi(2001, 1)), ("unknown_2048", f_vi(2048, 1)),
        ("packed_ints", f_ln(17, varint(1) + varint(300) + varint(M64)) + f_vi(17, 5) +
         f_ln(17, varint(2))),
        ("packed_range", f_ln(17, varint(1) + varint(0x80000000))),
        ("packed_truncated_varint", f_ln(17, b"\x80")), ("packed_empty", f_ln(17, b"")),
        ("packed_fixed32", f_ln(18, b"12345678") + f_fx(18, 4)),
        ("packed_fixed32_odd", f_ln(18, b"1234567")), ("packed_double", f_ln(21, b"12345678")),
        ("packed_double_odd", f_ln(21, b"1234")),
        ("packed_enum", f_ln(19, varint(0) + varint(2))),
        ("packed_enum_unknown", f_ln(19, varint(7))),
        ("repeated_string", f_ln(20, b"a") + f_ln(20, b"b")),
        ("repeated_string_varint", f_vi(20, 1)), ("repeated_string_utf8", f_ln(20, b"\xff")),
        ("singular_packed", f_ln(1, b"ab")), ("dup_i32", f_vi(1, 1) + f_vi(1, 2)),
    ]
    return out


def cases_node():
    out = [("level%d" % n, nest(n)) for n in (1, 2, 15, 16, 17, 18, 40)]
    out.append(("level16_trailing_unknown", f_ln(1, nest(15)) + f_vi(2, 1)))
    out.append(("level16_wire", f_vi(1, 1)))
    out.append(("unknown_in_leaf", f_ln(1, f_vi(5, 1))))
    return out


def cases_wide():
    out = [("all128", b"".join(f_vi(n, 1) for n in range(1, 129))), ("empty", b""),
           ("boundary", b"".join(f_vi(n, 1) for n in (1, 63, 64, 65, 127, 128)))]

    for n in (1, 63, 64, 65, 100, 127, 128):
        out.append(("one_%d" % n, f_vi(n, 1)))
        out.append(("dup_%d" % n, f_vi(n, 1) + f_vi(n, 1)))

    out += [("unknown_129", f_vi(129, 1)), ("wire_100", f_ln(100, b"a"))]
    return out


def cases_evolve():
    sub = lambda *fs: f_ln(4, b"".join(fs))
    full1 = f_ln(1, b"a") + f_ln(2, b"n") + f_vi(3, 1) + sub(f_vi(1, 5)) + f_ln(5, varint(1) +
                                                                                 varint(2))
    full3 = (f_ln(1, b"a") + f_vi(3, 3) + sub(f_vi(1, 5), f_ln(2, b"s"), f_vi(3, 1)) +
             f_vi(5, 7) + f_vi(7, 9))
    cases = [
        ("empty", b""), ("id", f_ln(1, b"a")), ("name", f_ln(2, b"n")), ("note", f_ln(6, b"n")),
        ("extra", f_vi(7, 1)), ("extra_range", f_vi(7, M64)), ("kind0", f_vi(3, 0)),
        ("kind1", f_vi(3, 1)), ("kind2", f_vi(3, 2)), ("kind3", f_vi(3, 3)),
        ("kind4", f_vi(3, 4)), ("kind_wire", f_ln(3, b"a")), ("sub_empty", sub()),
        ("sub_x", sub(f_vi(1, 1))), ("sub_y", sub(f_ln(2, b"s"))),
        ("sub_y_utf8", sub(f_ln(2, b"\xff"))), ("sub_z", sub(f_vi(3, 1))),
        ("sub_z_range", sub(f_vi(3, 2))), ("sub_x_y", sub(f_vi(1, 1), f_ln(2, b"s"))),
        ("sub_x_z", sub(f_vi(1, 1), f_vi(3, 1))), ("name_note", f_ln(2, b"n") + f_ln(6, b"n")),
        ("name_extra", f_ln(2, b"n") + f_vi(7, 1)), ("note_extra", f_ln(6, b"n") + f_vi(7, 1)),
        ("id_name_kind1", f_ln(1, b"a") + f_ln(2, b"n") + f_vi(3, 1)),
        ("tags_packed", f_ln(5, varint(1) + varint(2))), ("tags_single", f_vi(5, 1)),
        ("tags_range", f_ln(5, varint(1 << 31))), ("dup_id", f_ln(1, b"a") * 2),
        ("dup_name", f_ln(2, b"a") * 2), ("dup_sub", sub() * 2), ("unknown", f_vi(99, 1)),
        ("reserved_2_varint", f_vi(2, 1)), ("reserved_6_varint", f_vi(6, 1)),
        ("note_id", f_ln(1, b"a") + f_ln(6, b"n")),
        ("note_kind2_sub_y", f_ln(6, b"n") + f_vi(3, 2) + sub(f_ln(2, b"s"))),
        ("full1", full1), ("full3", full3),
    ]
    return cases, {"full1": full1, "full3": full3}


REJECTS = [
    ("proto2", 'syntax = "proto2";\nmessage M { optional int32 a = 1; }\n', "UNSUPPORTED"),
    ("no_syntax", "message M { int32 a = 1; }\n", "SYNTAX"),
    ("field_2048", 'syntax = "proto3";\nmessage M { int32 a = 2048; }\n', "NUMBER"),
    ("field_0", 'syntax = "proto3";\nmessage M { int32 a = 0; }\n', "NUMBER"),
    ("group", 'syntax = "proto3";\nmessage M { optional group G = 1 { int32 a = 1; } }\n',
     "UNSUPPORTED"),
    ("extensions", 'syntax = "proto3";\nmessage M { extensions 100 to 200; }\n', "UNSUPPORTED"),
    ("required", 'syntax = "proto3";\nmessage M { required int32 a = 1; }\n', "UNSUPPORTED"),
    ("enum_first_nonzero", 'syntax = "proto3";\nenum E { A = 1; }\nmessage M { E e = 1; }\n',
     "SCHEMA"),
    ("duplicate_number", 'syntax = "proto3";\nmessage M { int32 a = 1; int32 b = 1; }\n',
     "DUPLICATE"),
    ("unresolved", 'syntax = "proto3";\nmessage M { Nope a = 1; }\n', "UNRESOLVED"),
    ("reserved_number", 'syntax = "proto3";\nmessage M { reserved 1; int32 a = 1; }\n',
     "DUPLICATE"),
    ("too_many_fields", 'syntax = "proto3";\nmessage M {\n' +
     "".join("int32 f%d = %d;\n" % (n, n) for n in range(1, 130)) + "}\n", "LIMIT"),
]


def mutations(label, data, rng):
    """Every truncation, and a few byte values at every position."""
    out = []
    values = (0x00, 0x7F, 0x80, 0xFF) if len(data) <= 80 else (0x00, 0xFF)

    for n in range(len(data)):
        out.append(("%s.cut%d" % (label, n), data[:n]))

    for i in range(len(data)):
        for v in values:
            if data[i] != v:
                out.append(("%s.set%d=%02x" % (label, i, v), data[:i] + bytes([v]) + data[i + 1:]))

    out.append(("%s.junk" % label, data + bytes(rng.randrange(256) for _ in range(5))))
    return out


MUTATE = {"order": ["full"], "scalars": ["packed_ints", "fixed_all"], "node": ["level16"],
          "wide": ["boundary"]}
CASES = {"order": cases_order, "scalars": cases_scalars, "node": cases_node, "wide": cases_wide}


def official_check(sc, outdir, rows):
    try:
        from google.protobuf import __version__ as version
        from google.protobuf import descriptor_pb2, descriptor_pool, message_factory
    except ImportError:
        sys.exit("the Python package protobuf %s is needed (or pass --no-official)" % PINNED_PROTOBUF)

    if version != PINNED_PROTOBUF:
        sys.exit("protobuf %s is installed, the script is pinned to %s" % (version, PINNED_PROTOBUF))

    desc = os.path.join(outdir, sc["name"] + ".desc")
    subprocess.run(["protoc", "--proto_path=" + outdir, "--descriptor_set_out=" + desc,
                    os.path.join(outdir, sc["name"] + ".proto")], check=True)
    fds = descriptor_pb2.FileDescriptorSet()

    with open(desc, "rb") as fh:
        fds.ParseFromString(fh.read())

    pool = descriptor_pool.DescriptorPool()

    for fd in fds.file:
        pool.Add(fd)

    cls = message_factory.GetMessageClass(
        pool.FindMessageTypeByName("%s.%s" % (sc["package"], sc["root"])))
    bad, notes = [], []

    for label, data, code in rows:
        try:
            cls().ParseFromString(data)
            accepted = True
        except Exception:
            accepted = False

        if code == "OK" and not accepted:
            bad.append("%s: official refuses an OK case" % label)
        elif code == "UTF8" and accepted:
            bad.append("%s: official accepts invalid UTF-8" % label)
        elif code == "MALFORMED" and accepted:
            notes.append("%s: official accepts what we call malformed" % label)

    for line in notes[:20]:
        print("note", sc["name"], line)

    return bad


def write(path, text):
    with open(path, "w", newline="\n") as fh:
        fh.write(text)


def main():
    official = "--no-official" not in sys.argv[1:]
    outdir = os.path.normpath(OUT)
    rng = random.Random(20261130)
    lines = ["# Written by gen_ratchet_proto_verdicts.py. Do not edit.",
             "# schema FILE ROOT | reject FILE ROOT PERR | case LABEL CODE FIELD PATH HEX",
             ""]
    failures = []

    os.makedirs(outdir, exist_ok=True)

    for sc in SCHEMAS:
        write(os.path.join(outdir, sc["name"] + ".proto"), proto_text(sc))
        walker = Walker(sc)
        cases = CASES[sc["name"]]()
        base = dict(cases)

        for label in MUTATE[sc["name"]]:
            cases += mutations(label, base[label], rng)

        lines.append("schema %s.proto %s.%s" % (sc["name"], sc["package"], sc["root"]))
        rows = []

        for label, data in cases:
            code, field, path = walker.run(data)
            rows.append((label, data, code))
            lines.append("case %s %s %d %s %s" % (label, code, field,
                                                  ",".join(map(str, path)) or "-",
                                                  data.hex() or "-"))

        lines.append("")

        if official:
            failures += official_check(sc, outdir, rows)

    walkers = [Walker(sc) for sc in EVOLVE]
    cases, bases = cases_evolve()
    rng2 = random.Random(20261201)

    for label, data in list(bases.items()):
        cases += mutations(label, data, rng2)

    lines.append("multi evolve")

    for sc in EVOLVE:
        write(os.path.join(outdir, sc["name"] + ".proto"), proto_text(sc))
        lines.append("version %s.proto %s.%s" % (sc["name"], sc["package"], sc["root"]))

    per_version = [[] for _ in EVOLVE]

    for label, data in cases:
        results = [w.run(data)[0] for w in walkers]
        accepted = [i for i, code in enumerate(results) if code == "OK"]
        lines.append("mcase %s %s %s" % (label, accepted[-1] if accepted else "-",
                                         data.hex() or "-"))

        for i, code in enumerate(results):
            per_version[i].append((label, data, code))

    lines.append("")

    if official:
        for sc, rows in zip(EVOLVE, per_version):
            failures += official_check(sc, outdir, rows)

    for name, text, perr in REJECTS:
        write(os.path.join(outdir, "reject_%s.proto" % name), text)
        lines.append("reject reject_%s.proto M %s" % (name, perr))

    write(os.path.join(outdir, "verdicts.txt"), "\n".join(lines) + "\n")
    write(os.path.join(outdir, "limits"), "".join("%s %d\n" % kv for kv in LIMITS))

    for line in failures:
        print("MISMATCH", line)

    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
