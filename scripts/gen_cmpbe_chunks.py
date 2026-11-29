#!/usr/bin/env python3
"""Generate versioned cmpbe_chunks headers for all supported Mali DDK MBS2 layouts.

Reverse-engineered across the full DDK fleet (r38p1, r44p1, r49p1, r54p1, r54p3,
and r55p0 malioc) from cmpbe_chunk_read_MBS2, cmpbe_chunk_read_inner_*, and
cmpbe_chunk_cpp_print_* in each binary.

Outputs:
  - generated/cmpbe_chunks/cmpbe_chunks_r38p1.h  (CMPBE_CHUNKS_VERSION=38)
  - generated/cmpbe_chunks/cmpbe_chunks_r44p1.h  (CMPBE_CHUNKS_VERSION=44)
  - generated/cmpbe_chunks/cmpbe_chunks_r49p1.h  (CMPBE_CHUNKS_VERSION=49)
  - generated/cmpbe_chunks/cmpbe_chunks_r54p1.h  (CMPBE_CHUNKS_VERSION=54; covers r54p1 & r54p3)
  - generated/cmpbe_chunks/cmpbe_chunks_r55p0.h  (CMPBE_CHUNKS_VERSION=55; malioc r55p0)
  - cmpbe_chunks.h                               (version-dispatching umbrella header)
"""

from __future__ import annotations

import argparse
import os
from dataclasses import dataclass
from typing import List


@dataclass(frozen=True)
class ChunkVersionSpec:
    version_num: int
    tag: str
    ddk_label: str
    delta_summary: str
    # SYMB evolution
    symb_has_rack_index: bool       # False in r38p1 (0xc0); True in r44p1+ (0xc8)
    symb_has_fixp: bool             # True in r38p1..r54p3; False in r55p0 (0xb8)
    # SYMD evolution
    symd_has_force_invariance: bool # False in r38p1; True in r44p1+
    # SPDf evolution
    spdf_has_return_addr: bool      # True in r38p1..r49p1 (0x28); False in r54p1+ (0x20)
    # VLKN evolution
    vlkn_v2: bool                   # False in r38p1..r49p1 (4B); True in r54p1+ (16B + VDEP)
    vlkn_rq_stack_name: bool        # True in r38p1 (rq_stack_layers); False in r44p1+ (stack_layers)
    # FNMD evolution
    fnmd_size: int                  # 0x48 in r38p1; 0x58 in r44p1/r49p1; 0x50 in r54p1+
    # EBIN evolution
    ebin_prepass_u16: bool          # True in r38p1..r49p1; False (u32) in r54p1+
    ebin_has_reserved_u32: bool     # True in r44p1/r49p1 (+0x0c); False in r38p1 and r54p1+
    ebin_has_vlkn: bool             # True in r38p1..r54p3; False in r55p0 malioc
    ebin_has_sloc: bool             # False in r38p1..r49p1 (0x68); True in r54p1+ (0x70)
    # CXFB evolution
    cxfb_has_cxfe: bool             # True in r38p1..r44p1 (0x18); False in r49p1+ (0x08)
    # CMMN evolution
    cmmn_has_written_pos_fifo: bool # True in r38p1..r54p3; False in r55p0 malioc
    # CVER / CGEO evolution
    has_vrsm: bool                  # False in r38p1 (CVER=0xa8, CGEO=0xb8); True in r44p1+
    # KERN / CCOM / MBS2 r55p0 malioc extensions
    kern_has_reserved_enum: bool    # True in r55p0; False in r38p1..r54p3
    ccom_has_custom_ext: bool       # True in r55p0; False in r38p1..r54p3
    mbs2_has_ext8: bool             # True in r55p0 (0x68); False in r38p1..r54p3 (0x60)
    cmmn_has_fcst: bool = True      # False in r32p1-jm (CMMN=0x90, DBUG=0x10); True in r38p1+
    ebin_has_epta: bool = False     # True in r32p1-jm (EBIN=0x80, CBLE=0xa0); False in r38p1+

    @property
    def expected_symb_size(self) -> int:
        if not self.symb_has_rack_index:
            return 0xC0
        return 0xC8 if self.symb_has_fixp else 0xB8

    @property
    def expected_cmmn_size(self) -> int:
        return 0xA0 if self.cmmn_has_fcst else 0x90

    @property
    def expected_dbug_size(self) -> int:
        return 0x20 if self.cmmn_has_fcst else 0x10

    @property
    def expected_ebin_size(self) -> int:
        if self.ebin_has_epta:
            return 0x80
        if not self.ebin_has_vlkn:
            return 0x68
        return 0x70 if self.ebin_has_sloc else 0x68

    @property
    def expected_cble_size(self) -> int:
        return 0x20 + self.expected_ebin_size

    @property
    def expected_cver_size(self) -> int:
        return self.expected_cmmn_size + (0x10 if self.has_vrsm else 0x08)

    @property
    def expected_cgeo_size(self) -> int:
        return self.expected_cmmn_size + (0x20 if self.has_vrsm else 0x18)

    @property
    def expected_cxfb_size(self) -> int:
        return 0x18 if self.cxfb_has_cxfe else 0x08

    @property
    def expected_spdf_size(self) -> int:
        return 0x28 if self.spdf_has_return_addr else 0x20

    @property
    def expected_vlkn_size(self) -> int:
        return 0x10 if self.vlkn_v2 else 0x04

    @property
    def expected_mbs2_size(self) -> int:
        return 0x68 if self.mbs2_has_ext8 else 0x60


VERSIONS: List[ChunkVersionSpec] = [
    ChunkVersionSpec(
        version_num=32,
        tag="r32p1",
        ddk_label="r32p1-jm (MediaTek Ares Mali-G77 Valhall JM r32p1-01eac0)",
        delta_summary="Baseline Valhall JM MBS2 layout: CMMN=0x90 (no FCST), DBUG=0x10 (no FCST), EBIN=0x80 (+EPTA at +0x08..+0x1f), CBLE=0xa0, SYMB=0xc0 (no rack_index), CVER=0x98/CGEO=0xa8 (no VRSM), SPDf=0x28, VLKN=0x04, CXFB=0x18, FNMD=0x48.",
        symb_has_rack_index=False,
        symb_has_fixp=True,
        symd_has_force_invariance=False,
        spdf_has_return_addr=True,
        vlkn_v2=False,
        vlkn_rq_stack_name=True,
        fnmd_size=0x48,
        ebin_prepass_u16=True,
        ebin_has_reserved_u32=False,
        ebin_has_vlkn=True,
        ebin_has_sloc=False,
        cxfb_has_cxfe=True,
        cmmn_has_written_pos_fifo=True,
        has_vrsm=False,
        kern_has_reserved_enum=False,
        ccom_has_custom_ext=False,
        mbs2_has_ext8=False,
        cmmn_has_fcst=False,
        ebin_has_epta=True,
    ),
    ChunkVersionSpec(
        version_num=38,
        tag="r38p1",
        ddk_label="r38p1 (MediaTek corat r38p1-01eac0)",
        delta_summary="Baseline Valhall CSF MBS2 layout: SYMB=0xc0 (no rack_index), EBIN=0x68 (u16 prepass_flags, no sloc), SPDf=0x28 (+return_addr), VLKN=0x04 (rq_stack_layers), CXFB=0x18 (+CXFE), CVER=0xa8/CGEO=0xb8 (no VRSM), FNMD=0x48.",
        symb_has_rack_index=False,
        symb_has_fixp=True,
        symd_has_force_invariance=False,
        spdf_has_return_addr=True,
        vlkn_v2=False,
        vlkn_rq_stack_name=True,
        fnmd_size=0x48,
        ebin_prepass_u16=True,
        ebin_has_reserved_u32=False,
        ebin_has_vlkn=True,
        ebin_has_sloc=False,
        cxfb_has_cxfe=True,
        cmmn_has_written_pos_fifo=True,
        has_vrsm=False,
        kern_has_reserved_enum=False,
        ccom_has_custom_ext=False,
        mbs2_has_ext8=False,
    ),
    ChunkVersionSpec(
        version_num=44,
        tag="r44p1",
        ddk_label="r44p1 (MediaTek r44p1-01eac0 / lava / rothko)",
        delta_summary="Delta from r38p1: +rack_index in SYMB (0xc0->0xc8), +reserved u32 at EBIN+0x0c (shifts nof_reg to +0x10), +VRSM in CVER (0xa8->0xb0) & CGEO (0xb8->0xc0), +force_invariance in SYMD, VLKN.rq_stack_layers renamed to stack_layers, FNMD grew 0x48->0x58.",
        symb_has_rack_index=True,
        symb_has_fixp=True,
        symd_has_force_invariance=True,
        spdf_has_return_addr=True,
        vlkn_v2=False,
        vlkn_rq_stack_name=False,
        fnmd_size=0x58,
        ebin_prepass_u16=True,
        ebin_has_reserved_u32=True,
        ebin_has_vlkn=True,
        ebin_has_sloc=False,
        cxfb_has_cxfe=True,
        cmmn_has_written_pos_fifo=True,
        has_vrsm=True,
        kern_has_reserved_enum=False,
        ccom_has_custom_ext=False,
        mbs2_has_ext8=False,
    ),
    ChunkVersionSpec(
        version_num=49,
        tag="r49p1",
        ddk_label="r49p1 (MediaTek dash / OP5AA5L1 r49p1-03bet0)",
        delta_summary="Delta from r44p1: CXFE removed from CXFB (0x18->0x08, stride_0..3 only).",
        symb_has_rack_index=True,
        symb_has_fixp=True,
        symd_has_force_invariance=True,
        spdf_has_return_addr=True,
        vlkn_v2=False,
        vlkn_rq_stack_name=False,
        fnmd_size=0x58,
        ebin_prepass_u16=True,
        ebin_has_reserved_u32=True,
        ebin_has_vlkn=True,
        ebin_has_sloc=False,
        cxfb_has_cxfe=False,
        cmmn_has_written_pos_fifo=True,
        has_vrsm=True,
        kern_has_reserved_enum=False,
        ccom_has_custom_ext=False,
        mbs2_has_ext8=False,
    ),
    ChunkVersionSpec(
        version_num=54,
        tag="r54p1",
        ddk_label="r54p1 / r54p3 (MediaTek X6871 r54p1-11eac0 & Google r54p3-00eac0)",
        delta_summary="Delta from r49p1: EBIN prepass_flags widened to u32, reserved u32 removed (nof_reg back to +0x0c), +SLOC/SLIN added (EBIN 0x68->0x70, CBLE 0x88->0x90); SPDf return_addr removed (0x28->0x20); VLKN expanded with dynamic_outputs + depth_hint/VDEP (0x04->0x10); FNMD compacted 0x58->0x50.",
        symb_has_rack_index=True,
        symb_has_fixp=True,
        symd_has_force_invariance=True,
        spdf_has_return_addr=False,
        vlkn_v2=True,
        vlkn_rq_stack_name=False,
        fnmd_size=0x50,
        ebin_prepass_u16=False,
        ebin_has_reserved_u32=False,
        ebin_has_vlkn=True,
        ebin_has_sloc=True,
        cxfb_has_cxfe=False,
        cmmn_has_written_pos_fifo=True,
        has_vrsm=True,
        kern_has_reserved_enum=False,
        ccom_has_custom_ext=False,
        mbs2_has_ext8=False,
    ),
    ChunkVersionSpec(
        version_num=55,
        tag="r55p0",
        ddk_label="r55p0 (Arm Mali Offline Compiler libMali-Gxx_r55p0-00rel0.so)",
        delta_summary="Delta from r54p3: malioc r55p0 layout without FIXP in SYMB (0xc8->0xb8), without VLKN in EBIN, without written_pos_fifo_attrs in CMMN, +reserved_enum in KERN, +custom_ext0/1 in CCOM, +extension_tree8 in MBS2 (0x60->0x68).",
        symb_has_rack_index=True,
        symb_has_fixp=False,
        symd_has_force_invariance=True,
        spdf_has_return_addr=False,
        vlkn_v2=True,
        vlkn_rq_stack_name=False,
        fnmd_size=0x50,
        ebin_prepass_u16=False,
        ebin_has_reserved_u32=False,
        ebin_has_vlkn=False,
        ebin_has_sloc=True,
        cxfb_has_cxfe=False,
        cmmn_has_written_pos_fifo=False,
        has_vrsm=True,
        kern_has_reserved_enum=True,
        ccom_has_custom_ext=True,
        mbs2_has_ext8=True,
    ),
]


def render_version_header(spec: ChunkVersionSpec) -> str:
    guard = f"CMPBE_CHUNKS_{spec.tag.upper()}_H"

    # SYMD block
    if spec.symd_has_force_invariance:
        symd_tail = "    uint8_t force_invariance;        /* +0x0f */"
    else:
        symd_tail = "    uint8_t _pad_0f;                 /* +0x0f (force_invariance added in r44p1) */"

    # SYMB block
    symb_lines = [
        "    cmpbe_chunk_STRI name;                   /* +0x00 */",
        "    cmpbe_chunk_symbol_flags flags;          /* +0x10 */",
        "    cmpbe_chunk_SYMB_semantics semantics;    /* +0x14 */",
    ]
    if spec.symb_has_rack_index:
        symb_lines += [
            "    uint8_t rack_index;                      /* +0x18 */",
            "    uint32_t address;                        /* +0x1c */",
            "    uint16_t binding;                        /* +0x20 */",
            "    uint16_t location;                       /* +0x22 */",
            "    cmpbe_chunk_TYPE type;                   /* +0x28 */",
            "    uint32_t nof_rloc;                       /* +0x88 */",
            "    const struct cmpbe_chunk_RLOC* rloc;     /* +0x90 */",
            "    uint32_t nof_relo;                       /* +0x98 */",
            "    const struct cmpbe_chunk_RELO* relo;     /* +0xa0 */",
        ]
    else:
        symb_lines += [
            "    uint32_t address;                        /* +0x18 (no rack_index in r38p1) */",
            "    uint16_t binding;                        /* +0x1c */",
            "    uint16_t location;                       /* +0x1e */",
            "    cmpbe_chunk_TYPE type;                   /* +0x20 */",
            "    uint32_t nof_rloc;                       /* +0x80 */",
            "    const struct cmpbe_chunk_RLOC* rloc;     /* +0x88 */",
            "    uint32_t nof_relo;                       /* +0x90 */",
            "    const struct cmpbe_chunk_RELO* relo;     /* +0x98 */",
        ]
    if spec.symb_has_fixp:
        symb_lines += [
            "    uint32_t nof_fixp;",
            "    const struct cmpbe_chunk_FIXP* fixp;",
        ]
    symb_lines += [
        "    const struct cmpbe_chunk_SINI* sini;",
        "    const struct cmpbe_chunk_SYMD* symd;",
    ]

    # SPDf block
    spdf_lines = [
        "    uint32_t rt_count;                               /* +0x00 */",
        "    const uint8_t* rt_index;                         /* +0x08 */",
        "    const cmpbe_chunk_TPGE_scalar_size* size;        /* +0x10 */",
        "    const cmpbe_chunk_TPGE_scalar_type* type;        /* +0x18 */",
    ]
    if spec.spdf_has_return_addr:
        spdf_lines.append("    const uint32_t* return_addr;                     /* +0x20 */")

    # VLKN block
    if spec.vlkn_v2:
        vlkn_lines = [
            "    uint16_t used_set_bitmask;       /* +0x00 */",
            "    uint16_t stack_layers;           /* +0x02 */",
            "    uint8_t dynamic_outputs;         /* +0x04 */",
            "    const cmpbe_chunk_VLKN_depth_hint* depth_hint; /* +0x08 (cmpbe_chunk_VDEP*) */",
        ]
    else:
        stack_field = "rq_stack_layers" if spec.vlkn_rq_stack_name else "stack_layers"
        vlkn_lines = [
            "    uint16_t used_set_bitmask;       /* +0x00 */",
            f"    uint16_t {stack_field};         /* +0x02 */",
        ]

    # FNMD block
    if spec.fnmd_size == 0x48:
        fnmd_lines = [
            "    uint32_t nof_tvar;                       /* +0x00 */",
            "    const cmpbe_chunk_FSHA_variant* tvar;    /* +0x08 */",
            "    uint8_t flags_10[8];                     /* +0x10..+0x17 */",
            "    cmpbe_chunk_STRI pilot_name;             /* +0x18 */",
            "    cmpbe_chunk_STRI late_codegen;           /* +0x28 */",
            "    uint32_t attrib_mask;                    /* +0x38 */",
            "    uint32_t _reserved_3c[3];                /* +0x3c..+0x47 */",
        ]
    elif spec.fnmd_size == 0x58:
        fnmd_lines = [
            "    uint32_t nof_tvar;                       /* +0x00 */",
            "    const cmpbe_chunk_FSHA_variant* tvar;    /* +0x08 */",
            "    uint8_t is_other_function;               /* +0x10 */",
            "    uint8_t needs_structured_cfg;            /* +0x11 */",
            "    uint8_t is_vertex_piece;                 /* +0x12 */",
            "    uint8_t is_simd_state_caller;            /* +0x13 */",
            "    uint8_t is_callable_shaders_caller;      /* +0x14 */",
            "    uint8_t is_discarded_function;           /* +0x15 */",
            "    cmpbe_chunk_Register_mode reg_mode;      /* +0x18 */",
            "    uint8_t unk1c;                           /* +0x1c */",
            "    cmpbe_chunk_STRI pilot_name;             /* +0x20 */",
            "    cmpbe_chunk_STRI late_codegen;           /* +0x30 */",
            "    uint32_t attrib_mask;                    /* +0x40 */",
            "    uint32_t max_register_pressure;          /* +0x44 */",
            "    uint32_t mrtt;                           /* +0x48 */",
            "    uint32_t _ext_4c[3];                     /* +0x4c..+0x57 (r44p1/r49p1 tail) */",
        ]
    else:
        fnmd_lines = [
            "    uint32_t nof_tvar;                       /* +0x00 */",
            "    const cmpbe_chunk_FSHA_variant* tvar;    /* +0x08 */",
            "    uint8_t is_other_function;               /* +0x10 */",
            "    uint8_t needs_structured_cfg;            /* +0x11 */",
            "    uint8_t is_vertex_piece;                 /* +0x12 */",
            "    uint8_t is_simd_state_caller;            /* +0x13 */",
            "    uint8_t is_callable_shaders_caller;      /* +0x14 */",
            "    uint8_t is_discarded_function;           /* +0x15 */",
            "    cmpbe_chunk_Register_mode reg_mode;      /* +0x18 */",
            "    uint8_t unk1c;                           /* +0x1c */",
            "    cmpbe_chunk_STRI pilot_name;             /* +0x20 */",
            "    cmpbe_chunk_STRI late_codegen;           /* +0x30 */",
            "    uint32_t attrib_mask;                    /* +0x40 */",
            "    uint32_t max_register_pressure;          /* +0x44 */",
            "    uint32_t mrtt;                           /* +0x48 */",
        ]

    # EBIN block
    ebin_lines = [
        "    uint16_t rt_num;                         /* +0x00 */",
        "    uint16_t aux_idx;                        /* +0x02 */",
    ]
    if spec.ebin_prepass_u16:
        ebin_lines.append("    uint16_t prepass_flags;                  /* +0x04 */")
    else:
        ebin_lines.append("    cmpbe_chunk_FSHA_prepass_flags prepass_flags; /* +0x04 */")
    if spec.ebin_has_epta:
        ebin_lines += [
            "    uint32_t nof_epta_str;                   /* +0x08 (r32p1-jm) */",
            "    uint32_t nof_epta;                       /* +0x0c (r32p1-jm) */",
            "    const cmpbe_chunk_STRI* epta_str;        /* +0x10 (r32p1-jm) */",
            "    const void* epta;                        /* +0x18 (cmpbe_chunk_EPTA*, r32p1-jm) */",
            "    uint32_t data_section_offset;            /* +0x20 */",
            "    uint16_t nof_reg;                        /* +0x24 */",
            "    uint16_t nof_rmu;                        /* +0x26 */",
            "    uint32_t tls_size;                       /* +0x28 */",
            "    cmpbe_chunk_FSHA_flags flags;            /* +0x2c */",
            "    cmpbe_chunk_FSHA_variant variant;        /* +0x30 */",
        ]
    elif spec.ebin_has_reserved_u32:
        ebin_lines.append("    uint32_t data_section_offset;            /* +0x08 */")
        ebin_lines += [
            "    uint32_t reserved;                       /* +0x0c (r44p1/r49p1) */",
            "    uint16_t nof_reg;                        /* +0x10 */",
            "    uint16_t nof_rmu;                        /* +0x12 */",
            "    uint32_t tls_size;                       /* +0x14 */",
            "    cmpbe_chunk_FSHA_flags flags;            /* +0x18 */",
            "    cmpbe_chunk_FSHA_variant variant;        /* +0x1c */",
        ]
    else:
        ebin_lines.append("    uint32_t data_section_offset;            /* +0x08 */")
        ebin_lines += [
            "    uint16_t nof_reg;                        /* +0x0c */",
            "    uint16_t nof_rmu;                        /* +0x0e */",
            "    uint32_t tls_size;                       /* +0x10 */",
            "    cmpbe_chunk_FSHA_flags flags;            /* +0x14 */",
            "    cmpbe_chunk_FSHA_variant variant;        /* +0x18 */",
        ]
    ebin_lines += [
        "    const cmpbe_chunk_STRI* entrypoint_name; /* +0x20 */",
        "    const cmpbe_chunk_DBUG* dbug;            /* +0x28 */",
        "    const cmpbe_chunk_GREL* grel;            /* +0x30 */",
        "    const cmpbe_chunk_SPDf* spdf;            /* +0x38 */",
        "    const cmpbe_chunk_PDSC* pdsc;            /* +0x40 */",
    ]
    if spec.ebin_has_vlkn:
        ebin_lines.append("    const cmpbe_chunk_VLKN* vlkn;            /* +0x48 */")
    ebin_lines += [
        "    cmpbe_chunk_OBJC bytecode;               /* +0x50 (or +0x48 in r55p0) */",
        "    const cmpbe_chunk_FNMD* fnmd;",
    ]
    if spec.ebin_has_sloc:
        ebin_lines.append("    const cmpbe_chunk_SLOC* sloc;")

    # CXFB block
    cxfb_lines = [
        "    uint16_t stride_0;               /* +0x00 */",
        "    uint16_t stride_1;               /* +0x02 */",
        "    uint16_t stride_2;               /* +0x04 */",
        "    uint16_t stride_3;               /* +0x06 */",
    ]
    if spec.cxfb_has_cxfe:
        cxfb_lines += [
            "    uint32_t nof_cxfe;               /* +0x08 */",
            "    const struct cmpbe_chunk_CXFE* cxfe; /* +0x10 */",
        ]

    # CMMN block
    cmmn_lines = [
        "    cmpbe_chunk_VELA vela;                   /* +0x00 */",
        "    cmpbe_chunk_SSYM sinp;                   /* +0x08 */",
        "    cmpbe_chunk_SSYM sout;                   /* +0x18 */",
        "    cmpbe_chunk_SSYM suni;                   /* +0x28 */",
        "    cmpbe_chunk_SSYM simg;                   /* +0x38 */",
        "    cmpbe_chunk_SSYM ssmp;                   /* +0x48 */",
        "    cmpbe_chunk_SSYM s3bo;                   /* +0x58 */",
        "    cmpbe_chunk_UBUF ubuf;                   /* +0x68 */",
        "    uint16_t epilogue_jump_index;            /* +0x78 */",
    ]
    if spec.cmmn_has_written_pos_fifo:
        cmmn_lines.append("    uint16_t written_pos_fifo_attrs;         /* +0x7a */")
    if spec.cmmn_has_fcst:
        cmmn_lines += [
            "    uint32_t nof_fcst;                       /* +0x7c */",
            "    const struct cmpbe_chunk_FCST* fcst;     /* +0x80 */",
        ]
    cmmn_lines += [
        "    uint32_t nof_ebin;",
        "    const struct cmpbe_chunk_EBIN* ebin;",
        "    const struct cmpbe_chunk_CXFB* cxfb;",
    ]

    # KERN block
    kern_lines = [
        "    cmpbe_chunk_STRI name;                   /* +0x00 */",
        "    uint32_t nof_kpar;                       /* +0x10 */",
        "    const struct cmpbe_chunk_KPAR* kpar;     /* +0x18 */",
        "    uint32_t workgroup_local_size;           /* +0x20 */",
    ]
    if spec.kern_has_reserved_enum:
        kern_lines.append("    cmpbe_chunk_MBS2_reserved_enum reserved_enum; /* +0x24 */")
    kern_lines.append("    const cmpbe_chunk_KWGS* workgroup_size;  /* +0x28 */")

    # CCOM block
    ccom_lines = [
        "    cmpbe_chunk_CMMN cmmn;                   /* +0x00 */",
        "    cmpbe_chunk_KERN kern;                   /* +0xa0 */",
    ]
    if spec.ccom_has_custom_ext:
        ccom_lines += [
            "    const void* custom_ext0;                 /* +0xd0 */",
            "    const void* custom_ext1;                 /* +0xd8 */",
        ]

    # CVER block
    cver_lines = [
        "    cmpbe_chunk_CMMN cmmn;                   /* +0x00 */",
        "    const struct cmpbe_chunk_VMVW* vmvw;     /* +0xa0 */",
    ]
    if spec.has_vrsm:
        cver_lines.append("    const struct cmpbe_chunk_VRSM* vrsm;     /* +0xa8 */")

    # CGEO block
    cgeo_lines = [
        "    cmpbe_chunk_CMMN cmmn;                   /* +0x00 */",
        "    cmpbe_chunk_MGEO mgeo;                   /* +0xa0 */",
        "    const struct cmpbe_chunk_GSVC* gsvc;     /* +0xb0 */",
    ]
    if spec.has_vrsm:
        cgeo_lines.append("    const struct cmpbe_chunk_VRSM* vrsm;     /* +0xb8 */")

    dbug_tail = (
        "    uint32_t nof_fcst;                       /* +0x10 */\n"
        "    const struct cmpbe_chunk_FCST* fcst;     /* +0x18 */"
        if spec.cmmn_has_fcst
        else "    /* FCST added in r38p1 */"
    )

    # MBS2 block
    mbs2_lines = [
        "    uint32_t version;                        /* +0x00 */",
        "    cmpbe_chunk_VEHW vehw;                   /* +0x04 */",
        "    const struct cmpbe_chunk_CBLE* cble;     /* +0x10 */",
        "    const struct cmpbe_chunk_CCOM* ccom;     /* +0x18 */",
        "    const struct cmpbe_chunk_CFRA* cfra;     /* +0x20 */",
        "    const struct cmpbe_chunk_CVER* cver;     /* +0x28 */",
        "    const struct cmpbe_chunk_CTSC* ctsc;     /* +0x30 */",
        "    const struct cmpbe_chunk_CTSE* ctse;     /* +0x38 */",
        "    const struct cmpbe_chunk_CGEO* cgeo;     /* +0x40 */",
        "    const struct cmpbe_chunk_SSRC* ssrc;     /* +0x48 */",
        "    const struct cmpbe_chunk_BINS* variants; /* +0x50 */",
        "    const struct cmpbe_chunk_MOMD* momd;     /* +0x58 */",
    ]
    if spec.mbs2_has_ext8:
        mbs2_lines.append("    const void* extension_tree8;             /* +0x60 */")

    return f"""/* Auto-generated by scripts/gen_cmpbe_chunks.py -- DO NOT EDIT BY HAND.
 * MBS2 chunk layout: {spec.ddk_label}
 * CMPBE_CHUNKS_VERSION = {spec.version_num} ({spec.tag})
 * Evolution: {spec.delta_summary}
 */

#ifndef {guard}
#define {guard}

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {{
#endif

#define CMPBE_CHUNKS_ACTIVE_VERSION {spec.version_num}
#define CMPBE_CHUNKS_ACTIVE_TAG "{spec.tag}"

typedef uint8_t b8;

/* Forward declarations */
struct cmpbe_chunk_TYPE;
struct cmpbe_chunk_TPAC;
struct cmpbe_chunk_TPAR;
struct cmpbe_chunk_TPGE;
struct cmpbe_chunk_TPIB;
struct cmpbe_chunk_TPMA;
struct cmpbe_chunk_TPPO;
struct cmpbe_chunk_TPQU;
struct cmpbe_chunk_TPPR;
struct cmpbe_chunk_TPPW;
struct cmpbe_chunk_TPSA;
struct cmpbe_chunk_TPST;
struct cmpbe_chunk_TPSE;
struct cmpbe_chunk_TPMD;
struct cmpbe_chunk_RLOC;
struct cmpbe_chunk_RELO;
struct cmpbe_chunk_FIXP;
struct cmpbe_chunk_SINI;
struct cmpbe_chunk_SYMD;
struct cmpbe_chunk_SYMB;
struct cmpbe_chunk_DBUG;
struct cmpbe_chunk_FCST;
struct cmpbe_chunk_GREL;
struct cmpbe_chunk_SPDf;
struct cmpbe_chunk_PDSC;
struct cmpbe_chunk_VLKN;
struct cmpbe_chunk_FNMD;
struct cmpbe_chunk_SLOC;
struct cmpbe_chunk_EBIN;
struct cmpbe_chunk_CXFB;
struct cmpbe_chunk_CXFE;
struct cmpbe_chunk_KWGS;
struct cmpbe_chunk_KPAR;
struct cmpbe_chunk_KERN;
struct cmpbe_chunk_CBLE;
struct cmpbe_chunk_CCOM;
struct cmpbe_chunk_CVER;
struct cmpbe_chunk_CFRA;
struct cmpbe_chunk_CTSC;
struct cmpbe_chunk_CTSE;
struct cmpbe_chunk_CGEO;
struct cmpbe_chunk_SSRC;
struct cmpbe_chunk_MOMD;
struct cmpbe_chunk_PLOC;
struct cmpbe_chunk_FOTV;
struct cmpbe_chunk_OUTV;
struct cmpbe_chunk_LCAL;
struct cmpbe_chunk_BLDM;
struct cmpbe_chunk_AINF;
struct cmpbe_chunk_ACHN;
struct cmpbe_chunk_SPAS;
struct cmpbe_chunk_VMVW;
struct cmpbe_chunk_VRSM;
struct cmpbe_chunk_MTES;
struct cmpbe_chunk_MGEO;
struct cmpbe_chunk_GSVC;

typedef enum {{
    CMPBE_VEHW_CORE_DEFAULT = 0x00,
    CMPBE_VEHW_CORE_0x0B    = 0x0b,
    CMPBE_VEHW_CORE_0x0C    = 0x0c,
    CMPBE_VEHW_CORE_0x0D    = 0x0d,
    CMPBE_VEHW_CORE_0x0E    = 0x0e,
    CMPBE_VEHW_CORE_0x10    = 0x10,
    CMPBE_VEHW_CORE_0x11    = 0x11,
    CMPBE_VEHW_CORE_0x12    = 0x12,
    CMPBE_VEHW_CORE_0x15    = 0x15,
    CMPBE_VEHW_CORE_0x16    = 0x16,
    CMPBE_VEHW_CORE_0x17    = 0x17,
    CMPBE_VEHW_CORE_0x18    = 0x18,
    CMPBE_VEHW_CORE_0x19    = 0x19,
    CMPBE_VEHW_CORE_0x1B    = 0x1b,
    CMPBE_VEHW_CORE_VALHALL = 0x1c,
    CMPBE_VEHW_CORE_0x1E    = 0x1e,
    CMPBE_VEHW_CORE_0x1F    = 0x1f,
    CMPBE_VEHW_CORE_0x20    = 0x20,
    CMPBE_VEHW_CORE_0x21    = 0x21,
    CMPBE_VEHW_CORE_0x22    = 0x22,
    CMPBE_VEHW_CORE_0x23    = 0x23,
    CMPBE_VEHW_CORE_0x24    = 0x24,
    CMPBE_VEHW_CORE_0x25    = 0x25,
    CMPBE_VEHW_CORE_0x26    = 0x26
}} cmpbe_chunk_VEHW_core;

typedef enum {{
    CMPBE_VELA_LANG_1     = 0x1,
    CMPBE_VELA_LANG_2     = 0x2,
    CMPBE_VELA_LANG_3     = 0x3,
    CMPBE_VELA_LANG_4     = 0x4,
    CMPBE_VELA_LANG_5     = 0x5,
    CMPBE_VELA_LANG_SPIRV = 0x7,
    CMPBE_VELA_LANG_8     = 0x8
}} cmpbe_chunk_VELA_lang;

typedef enum {{
    CMPBE_TYPE_SCALAR_BOOL  = 0x1,
    CMPBE_TYPE_SCALAR_INT   = 0x2,
    CMPBE_TYPE_SCALAR_UINT  = 0x3,
    CMPBE_TYPE_SCALAR_FLOAT = 0x4
}} cmpbe_chunk_TPGE_scalar_type;

typedef enum {{
    CMPBE_TYPE_SIZE_8BIT  = 0x0,
    CMPBE_TYPE_SIZE_16BIT = 0x1,
    CMPBE_TYPE_SIZE_32BIT = 0x2,
    CMPBE_TYPE_SIZE_64BIT = 0x3
}} cmpbe_chunk_TPGE_scalar_size;

typedef enum {{
    CMPBE_PRECISION_LOW    = 0x0,
    CMPBE_PRECISION_MEDIUM = 0x1,
    CMPBE_PRECISION_HIGH   = 0x2,
    CMPBE_PRECISION_3      = 0x3
}} cmpbe_chunk_TPGE_precision;

typedef enum {{
    CMPBE_AUX_QUAL_NONE          = 0x00,
    CMPBE_AUX_QUAL_SMOOTH        = 0x01,
    CMPBE_AUX_QUAL_FLAT          = 0x02,
    CMPBE_AUX_QUAL_NOPERSPECTIVE = 0x04,
    CMPBE_AUX_QUAL_INTERP_MASK   = 0x07,
    CMPBE_AUX_QUAL_PUSH_CONSTANT = 0x08,
    CMPBE_AUX_QUAL_CENTROID      = 0x10,
    CMPBE_AUX_QUAL_SAMPLE        = 0x20,
    CMPBE_AUX_QUAL_STORAGE_MASK  = 0x38
}} cmpbe_chunk_TPGE_aux_qualifier;

typedef enum {{
    CMPBE_SYM_FLAG_NONE       = 0x000,
    CMPBE_SYM_FLAG_UNIFORM    = 0x024,
    CMPBE_SYM_FLAG_BUFFER_VAR = 0x824
}} cmpbe_chunk_symbol_flags;

typedef enum {{
    CMPBE_SEMANTICS_NONE = 0x0
}} cmpbe_chunk_SYMB_semantics;

typedef enum {{
    CMPBE_LAYOUT_STD140 = 0x0,
    CMPBE_LAYOUT_STD430 = 0x1
}} cmpbe_chunk_TPIB_layout;

typedef enum {{
    CMPBE_KIND_UNIFORM_BLOCK = 0x0,
    CMPBE_KIND_STORAGE_BLOCK = 0x1,
    CMPBE_KIND_INPUT_BLOCK   = 0x2,
    CMPBE_KIND_OUTPUT_BLOCK  = 0x3,
    CMPBE_KIND_4             = 0x4
}} cmpbe_chunk_TPIB_kind;

typedef enum {{
    CMPBE_TPPO_ADDRSPACE_PRIVATE   = 0x0,
    CMPBE_TPPO_ADDRSPACE_CONSTANT  = 0x1,
    CMPBE_TPPO_ADDRSPACE_WORKGROUP = 0x2,
    CMPBE_TPPO_ADDRSPACE_GLOBAL    = 0x3
}} cmpbe_chunk_TPPO_address_space;

typedef enum {{
    CMPBE_PREPASS_FLAG_NONE = 0x0
}} cmpbe_chunk_FSHA_prepass_flags;

typedef enum {{
    CMPBE_FSHA_FLAG_COMPUTE = 0x42000,
    CMPBE_FSHA_FLAG_AUX_ALT = 0x20042000
}} cmpbe_chunk_FSHA_flags;

typedef enum {{
    CMPBE_VARIANT_DEFAULT = 0x00,
    CMPBE_VARIANT_ASTC    = 0x80
}} cmpbe_chunk_FSHA_variant;

typedef enum {{
    CMPBE_MBS2_RESERVED_DEFAULT = 0x0
}} cmpbe_chunk_MBS2_reserved_enum;

typedef enum {{
    CMPBE_RELO_KIND_2   = 0x2,
    CMPBE_RELO_KIND_3   = 0x3,
    CMPBE_RELO_KIND_4   = 0x4,
    CMPBE_RELO_KIND_0xD = 0xd
}} cmpbe_chunk_RELO_kind;

typedef enum {{
    CMPBE_REG_MODE_0 = 0x0,
    CMPBE_REG_MODE_1 = 0x1,
    CMPBE_REG_MODE_2 = 0x2,
    CMPBE_REG_MODE_3 = 0x3,
    CMPBE_REG_MODE_4 = 0x4,
    CMPBE_REG_MODE_5 = 0x5,
    CMPBE_REG_MODE_6 = 0x6,
    CMPBE_REG_MODE_7 = 0x7,
    CMPBE_REG_MODE_8 = 0x8
}} cmpbe_chunk_Register_mode;

typedef uint32_t cmpbe_chunk_TPMD_flags;
typedef uint32_t cmpbe_chunk_KPAR_flags;
typedef uint32_t cmpbe_chunk_BLDM_flags;
typedef uint32_t cmpbe_chunk_SLOC_flags;
typedef uint32_t cmpbe_chunk_VLKN_depth_hint;
typedef uint32_t cmpbe_chunk_ACHN_kind;
typedef uint32_t cmpbe_chunk_MTES_primitive_mode;
typedef uint32_t cmpbe_chunk_MTES_vertex_spacing;
typedef uint32_t cmpbe_chunk_MTES_ordering;
typedef uint32_t cmpbe_chunk_MGEO_input_primitive_mode;
typedef uint32_t cmpbe_chunk_MGEO_output_primitive_mode;

typedef struct cmpbe_chunk_VEHW {{
    cmpbe_chunk_VEHW_core core;      /* +0x00 */
    uint32_t major;                  /* +0x04 */
    uint32_t minor;                  /* +0x08 */
}} cmpbe_chunk_VEHW;

typedef struct cmpbe_chunk_VELA {{
    cmpbe_chunk_VELA_lang lang;      /* +0x00 */
}} cmpbe_chunk_VELA;

typedef struct cmpbe_chunk_STRI {{
    uint32_t size;                   /* +0x00 */
    const uint8_t* data;             /* +0x08 */
}} cmpbe_chunk_STRI;

typedef struct cmpbe_chunk_BINS {{
    uint32_t size;                   /* +0x00 */
    const uint8_t* data;             /* +0x08 */
}} cmpbe_chunk_BINS;

typedef struct cmpbe_chunk_SSYM {{
    uint32_t count;                  /* +0x00 */
    const struct cmpbe_chunk_SYMB* symb; /* +0x08 */
}} cmpbe_chunk_SSYM;

typedef struct cmpbe_chunk_UBUF {{
    uint32_t count;                  /* +0x00 */
    const uint32_t* sizes;           /* +0x08 */
}} cmpbe_chunk_UBUF;

typedef struct cmpbe_chunk_TPAC {{
    uint32_t offset;                 /* +0x00 */
}} cmpbe_chunk_TPAC;

typedef struct cmpbe_chunk_TPGE {{
    cmpbe_chunk_TPGE_scalar_type scalar_type;     /* +0x00 */
    uint8_t vector_size;                          /* +0x04 */
    cmpbe_chunk_TPGE_scalar_size scalar_size;     /* +0x08 */
    cmpbe_chunk_TPGE_precision precision;         /* +0x0c */
    uint32_t stride;                              /* +0x10 */
    cmpbe_chunk_TPGE_aux_qualifier aux_qualifier; /* +0x14 */
    uint8_t component;                            /* +0x18 */
}} cmpbe_chunk_TPGE;

typedef struct cmpbe_chunk_TPMA {{
    uint8_t nof_columns;             /* +0x00 */
    b8 is_row_major;                 /* +0x01 */
    uint16_t major_stride;           /* +0x02 */
    cmpbe_chunk_TPGE column_type;    /* +0x04 */
}} cmpbe_chunk_TPMA;

typedef struct cmpbe_chunk_TPQU {{
    cmpbe_chunk_TPGE_scalar_size scalar_size; /* +0x00 */
}} cmpbe_chunk_TPQU;

typedef struct cmpbe_chunk_TPPR {{
    cmpbe_chunk_TPGE_scalar_size scalar_size; /* +0x00 */
}} cmpbe_chunk_TPPR;

typedef struct cmpbe_chunk_TPPW {{
    cmpbe_chunk_TPGE_scalar_size scalar_size; /* +0x00 */
}} cmpbe_chunk_TPPW;

typedef struct cmpbe_chunk_TPSA {{
    uint32_t kind;                   /* +0x00 */
}} cmpbe_chunk_TPSA;

typedef struct cmpbe_chunk_TPMD {{
    cmpbe_chunk_TPMD_flags flags;    /* +0x00 */
    uint8_t unk4;                    /* +0x04 */
    uint8_t unk5;                    /* +0x05 */
    uint8_t unk6;                    /* +0x06 */
}} cmpbe_chunk_TPMD;

typedef struct cmpbe_chunk_TYPE {{
    const struct cmpbe_chunk_TPAC* tpac; /* +0x00 */
    const struct cmpbe_chunk_TPAR* tpar; /* +0x08 */
    const struct cmpbe_chunk_TPGE* tpge; /* +0x10 */
    const struct cmpbe_chunk_TPIB* tpib; /* +0x18 */
    const struct cmpbe_chunk_TPMA* tpma; /* +0x20 */
    const struct cmpbe_chunk_TPPO* tppo; /* +0x28 */
    const struct cmpbe_chunk_TPQU* tpqu; /* +0x30 */
    const struct cmpbe_chunk_TPPR* tppr; /* +0x38 */
    const struct cmpbe_chunk_TPPW* tppw; /* +0x40 */
    const struct cmpbe_chunk_TPSA* tpsa; /* +0x48 */
    const struct cmpbe_chunk_TPST* tpst; /* +0x50 */
    const struct cmpbe_chunk_TPMD* tpmd; /* +0x58 */
}} cmpbe_chunk_TYPE;

typedef struct cmpbe_chunk_TPAR {{
    uint32_t array_size;             /* +0x00 */
    cmpbe_chunk_TYPE element_type;   /* +0x08 */
}} cmpbe_chunk_TPAR;

typedef struct cmpbe_chunk_TPPO {{
    cmpbe_chunk_TPGE_scalar_size scalar_size;     /* +0x00 */
    cmpbe_chunk_TPPO_address_space address_space; /* +0x04 */
    cmpbe_chunk_TYPE pointed_type;                /* +0x08 */
}} cmpbe_chunk_TPPO;

typedef struct cmpbe_chunk_TPIB {{
    cmpbe_chunk_TPIB_layout layout;          /* +0x00 */
    cmpbe_chunk_TPIB_kind kind;              /* +0x04 */
    uint32_t stride;                         /* +0x08 */
    uint32_t nof_members;                    /* +0x0c */
    const struct cmpbe_chunk_TPSE* tpse;     /* +0x10 */
    const struct cmpbe_chunk_STRI* instance_name; /* +0x18 */
}} cmpbe_chunk_TPIB;

typedef struct cmpbe_chunk_TPST {{
    uint32_t stride;                         /* +0x00 */
    uint32_t nof_members;                    /* +0x04 */
    cmpbe_chunk_STRI type_name;              /* +0x08 */
    const struct cmpbe_chunk_TPSE* tpse;     /* +0x18 */
}} cmpbe_chunk_TPST;

typedef struct cmpbe_chunk_TPSE {{
    cmpbe_chunk_STRI name;                   /* +0x00 */
    uint32_t offset;                         /* +0x10 */
    uint16_t xfb_offset;                     /* +0x14 */
    cmpbe_chunk_symbol_flags flags;          /* +0x18 */
    uint16_t location;                       /* +0x1c */
    cmpbe_chunk_SYMB_semantics semantics;    /* +0x20 */
    cmpbe_chunk_TYPE type;                   /* +0x28 */
}} cmpbe_chunk_TPSE;

typedef struct cmpbe_chunk_RLOC {{
    uint16_t sym_idx;                /* +0x00 */
    uint16_t reg_offset;             /* +0x02 */
    uint16_t uni_offset;             /* +0x04 */
    uint16_t size;                   /* +0x06 */
}} cmpbe_chunk_RLOC;

typedef struct cmpbe_chunk_RELO {{
    uint32_t offset;                 /* +0x00 */
    cmpbe_chunk_RELO_kind kind;      /* +0x04 */
    uint8_t section_idx;             /* +0x08 */
}} cmpbe_chunk_RELO;

typedef struct cmpbe_chunk_FIXP {{
    uint32_t kind;                   /* +0x00 */
    uint32_t offset;                 /* +0x04 */
    uint32_t value;                  /* +0x08 */
    b8 needs_high;                   /* +0x0c */
}} cmpbe_chunk_FIXP;

typedef struct cmpbe_chunk_SINI {{
    uint32_t count;                  /* +0x00 */
    const uint32_t* values;          /* +0x08 */
}} cmpbe_chunk_SINI;

typedef struct cmpbe_chunk_SYMD {{
    uint32_t size;                   /* +0x00 */
    uint32_t alignment;              /* +0x04 */
    uint32_t addressspace;           /* +0x08 */
    uint8_t sym_hidden;              /* +0x0c */
    uint8_t sym_restrict;            /* +0x0d */
    b8 may_read_yuv;                 /* +0x0e */
{symd_tail}
}} cmpbe_chunk_SYMD;

/* size: 0x{spec.expected_symb_size:02x} ({spec.expected_symb_size} bytes) */
typedef struct cmpbe_chunk_SYMB {{
{chr(10).join(symb_lines)}
}} cmpbe_chunk_SYMB;

typedef struct cmpbe_chunk_FCST {{
    uint16_t size;                   /* +0x00 */
    uint16_t reg_offset;             /* +0x02 */
    uint32_t value;                  /* +0x04 */
}} cmpbe_chunk_FCST;

typedef struct cmpbe_chunk_OBJC {{
    uint32_t size;                   /* +0x00 */
    const uint8_t* byte_code;        /* +0x08 */
}} cmpbe_chunk_OBJC;

typedef struct cmpbe_chunk_DBUG {{
    uint32_t nof_rloc;                       /* +0x00 */
    const struct cmpbe_chunk_RLOC* rloc;     /* +0x08 */
{dbug_tail}
}} cmpbe_chunk_DBUG;

typedef struct cmpbe_chunk_GREL {{
    uint32_t nof_global_relo;                /* +0x00 */
    const struct cmpbe_chunk_RELO* relo;     /* +0x08 */
}} cmpbe_chunk_GREL;

/* size: 0x{spec.expected_spdf_size:02x} ({spec.expected_spdf_size} bytes) */
typedef struct cmpbe_chunk_SPDf {{
{chr(10).join(spdf_lines)}
}} cmpbe_chunk_SPDf;

typedef struct cmpbe_chunk_PDSC {{
    uint16_t varying0;               /* +0x00 */
    uint16_t varying1;               /* +0x02 */
    uint8_t primary_shader_wait;     /* +0x04 */
}} cmpbe_chunk_PDSC;

/* size: 0x{spec.expected_vlkn_size:02x} ({spec.expected_vlkn_size} bytes) */
typedef struct cmpbe_chunk_VLKN {{
{chr(10).join(vlkn_lines)}
}} cmpbe_chunk_VLKN;

/* size: 0x{spec.fnmd_size:02x} ({spec.fnmd_size} bytes) */
typedef struct cmpbe_chunk_FNMD {{
{chr(10).join(fnmd_lines)}
}} cmpbe_chunk_FNMD;

typedef struct cmpbe_chunk_SLOC {{
    uint32_t nof_bins;                       /* +0x00 */
    const struct cmpbe_chunk_BINS* bins;     /* +0x08 */
    uint32_t nof_u32_1;                      /* +0x10 */
    const uint32_t* u32_1;                   /* +0x18 */
    cmpbe_chunk_SLOC_flags flags;            /* +0x20 */
    const void* slin;                        /* +0x28 */
    uint64_t reserved;                       /* +0x30 */
}} cmpbe_chunk_SLOC;

/* size: 0x{spec.expected_ebin_size:02x} ({spec.expected_ebin_size} bytes) */
typedef struct cmpbe_chunk_EBIN {{
{chr(10).join(ebin_lines)}
}} cmpbe_chunk_EBIN;

typedef struct cmpbe_chunk_CXFE {{
    uint16_t buffer;                 /* +0x00 */
    uint16_t offset;                 /* +0x02 */
}} cmpbe_chunk_CXFE;

/* size: 0x{spec.expected_cxfb_size:02x} ({spec.expected_cxfb_size} bytes) */
typedef struct cmpbe_chunk_CXFB {{
{chr(10).join(cxfb_lines)}
}} cmpbe_chunk_CXFB;

/* size: 0xa0 (160 bytes) */
typedef struct cmpbe_chunk_CMMN {{
{chr(10).join(cmmn_lines)}
}} cmpbe_chunk_CMMN;

typedef struct cmpbe_chunk_KWGS {{
    uint32_t x;                      /* +0x00 */
    uint32_t y;                      /* +0x04 */
    uint32_t z;                      /* +0x08 */
}} cmpbe_chunk_KWGS;

typedef struct cmpbe_chunk_KPAR {{
    cmpbe_chunk_STRI declared_name;          /* +0x00 */
    cmpbe_chunk_STRI uniform_name;           /* +0x10 */
    cmpbe_chunk_KPAR_flags flags;            /* +0x20 */
}} cmpbe_chunk_KPAR;

typedef struct cmpbe_chunk_KERN {{
{chr(10).join(kern_lines)}
}} cmpbe_chunk_KERN;

/* size: 0x{spec.expected_cble_size:02x} ({spec.expected_cble_size} bytes) */
typedef struct cmpbe_chunk_CBLE {{
    cmpbe_chunk_SSYM suni;                   /* +0x00 */
    cmpbe_chunk_UBUF ubuf;                   /* +0x10 */
    cmpbe_chunk_EBIN ebin;                   /* +0x20 */
}} cmpbe_chunk_CBLE;

typedef struct cmpbe_chunk_CCOM {{
{chr(10).join(ccom_lines)}
}} cmpbe_chunk_CCOM;

typedef struct cmpbe_chunk_SPAS {{
    uint16_t resource_read_mask;             /* +0x00 */
    uint16_t resource_write_mask;            /* +0x02 */
}} cmpbe_chunk_SPAS;

typedef struct cmpbe_chunk_VMVW {{
    uint8_t num_views;                       /* +0x00 */
}} cmpbe_chunk_VMVW;

typedef struct cmpbe_chunk_VRSM {{
    uint16_t potential_vrs_modes_mask;       /* +0x00 */
}} cmpbe_chunk_VRSM;

/* size: 0x{spec.expected_cver_size:02x} ({spec.expected_cver_size} bytes) */
typedef struct cmpbe_chunk_CVER {{
{chr(10).join(cver_lines)}
}} cmpbe_chunk_CVER;

typedef struct cmpbe_chunk_OUTV {{
    cmpbe_chunk_STRI name;                   /* +0x00 */
    cmpbe_chunk_TYPE type;                   /* +0x10 */
    uint16_t location;                       /* +0x70 */
    uint16_t nb_locations_used;              /* +0x72 */
}} cmpbe_chunk_OUTV;

typedef struct cmpbe_chunk_FOTV {{
    uint8_t nb_outputs;                      /* +0x00 */
    const struct cmpbe_chunk_OUTV* outputs;  /* +0x08 */
}} cmpbe_chunk_FOTV;

typedef struct cmpbe_chunk_LCAL {{
    uint8_t local_storage_size;              /* +0x00 */
}} cmpbe_chunk_LCAL;

typedef struct cmpbe_chunk_BLDM {{
    cmpbe_chunk_BLDM_flags flags;            /* +0x00 */
}} cmpbe_chunk_BLDM;

typedef struct cmpbe_chunk_ACHN {{
    cmpbe_chunk_STRI sampler_name;           /* +0x00 */
    cmpbe_chunk_STRI uniform_name;           /* +0x10 */
    cmpbe_chunk_ACHN_kind kind;              /* +0x20 */
    uint8_t rt;                              /* +0x24 */
    uint8_t sampler_component;               /* +0x25 */
    uint8_t uniform_component;               /* +0x26 */
}} cmpbe_chunk_ACHN;

typedef struct cmpbe_chunk_AINF {{
    uint32_t count;                          /* +0x00 */
    const struct cmpbe_chunk_ACHN* achn;     /* +0x08 */
}} cmpbe_chunk_AINF;

typedef struct cmpbe_chunk_CFRA {{
    cmpbe_chunk_CMMN cmmn;                   /* +0x00 */
    const struct cmpbe_chunk_FOTV* output_vars; /* +0xa0 */
    const struct cmpbe_chunk_LCAL* lcal;     /* +0xa8 */
    const struct cmpbe_chunk_BLDM* bldm;     /* +0xb0 */
    const struct cmpbe_chunk_AINF* alpha_info; /* +0xb8 */
    const struct cmpbe_chunk_SPAS* spas;     /* +0xc0 */
}} cmpbe_chunk_CFRA;

typedef struct cmpbe_chunk_MTES {{
    uint32_t n_vertices;                         /* +0x00 */
    cmpbe_chunk_MTES_primitive_mode primitive_mode; /* +0x04 */
    cmpbe_chunk_MTES_vertex_spacing vertex_spacing; /* +0x08 */
    cmpbe_chunk_MTES_ordering ordering;          /* +0x0c */
    b8 point_mode;                               /* +0x10 */
}} cmpbe_chunk_MTES;

typedef struct cmpbe_chunk_CTSC {{
    cmpbe_chunk_CMMN cmmn;                   /* +0x00 */
    uint32_t workgroup_local_size;           /* +0xa0 */
    cmpbe_chunk_MTES mtes;                   /* +0xa4 */
}} cmpbe_chunk_CTSC;

typedef struct cmpbe_chunk_CTSE {{
    cmpbe_chunk_CMMN cmmn;                   /* +0x00 */
    cmpbe_chunk_MTES mtes;                   /* +0xa0 */
}} cmpbe_chunk_CTSE;

typedef struct cmpbe_chunk_MGEO {{
    uint16_t n_invocations;                          /* +0x00 */
    uint16_t max_vertices;                           /* +0x02 */
    cmpbe_chunk_MGEO_input_primitive_mode input_primitive_mode;   /* +0x04 */
    cmpbe_chunk_MGEO_output_primitive_mode output_primitive_mode; /* +0x08 */
}} cmpbe_chunk_MGEO;

typedef struct cmpbe_chunk_GSVC {{
    uint16_t nof_layers;                     /* +0x00 */
    const uint32_t* index_counts;            /* +0x08 */
    uint32_t nof_vertices;                   /* +0x10 */
    uint32_t primitives_generated;           /* +0x14 */
}} cmpbe_chunk_GSVC;

/* size: 0x{spec.expected_cgeo_size:02x} ({spec.expected_cgeo_size} bytes) */
typedef struct cmpbe_chunk_CGEO {{
{chr(10).join(cgeo_lines)}
}} cmpbe_chunk_CGEO;

typedef struct cmpbe_chunk_SSRC {{
    uint32_t extra;                          /* +0x00 */
    uint32_t nb_bins;                        /* +0x04 */
    const struct cmpbe_chunk_BINS* shader_sources; /* +0x08 */
}} cmpbe_chunk_SSRC;

typedef struct cmpbe_chunk_PLOC {{
    uint16_t reg_offset;                     /* +0x00 */
    uint16_t size;                           /* +0x02 */
    uint16_t orig_offset;                    /* +0x04 */
}} cmpbe_chunk_PLOC;

typedef struct cmpbe_chunk_MOMD {{
    uint8_t prealloc_uni_buffers;                /* +0x00 */
    uint8_t prealloc_fau;                        /* +0x01 */
    uint8_t ble_preserve_registers;              /* +0x02 */
    uint8_t essl_on_spirv;                       /* +0x03 */
    uint8_t has_callable_blend_shaders;          /* +0x04 */
    uint8_t atest_wait_on_6_7;                   /* +0x05 */
    uint8_t gfx_hal;                             /* +0x06 */
    uint8_t robustness;                          /* +0x07 */
    uint8_t per_sample_shading;                  /* +0x08 */
    uint8_t setup_fau_in_pilot;                  /* +0x09 */
    uint8_t has_simd_call;                       /* +0x0a */
    uint8_t has_simd_with_static_stack_frame;    /* +0x0b */
    uint8_t unk_0c[9];                           /* +0x0c..+0x14 */
    uint32_t max_prealloc_addr;                  /* +0x18 */
    uint16_t unk_1c;                             /* +0x1c */
    uint32_t nof_ploc;                           /* +0x20 */
    const struct cmpbe_chunk_PLOC* ploc;         /* +0x28 */
}} cmpbe_chunk_MOMD;

/* size: 0x{spec.expected_mbs2_size:02x} ({spec.expected_mbs2_size} bytes) */
typedef struct cmpbe_chunk_MBS2 {{
{chr(10).join(mbs2_lines)}
}} cmpbe_chunk_MBS2;

#if defined(__cplusplus)
#define CMPBE_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
#define CMPBE_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#else
#define CMPBE_STATIC_ASSERT(cond, msg)
#endif

CMPBE_STATIC_ASSERT(sizeof(cmpbe_chunk_SYMB) == 0x{spec.expected_symb_size:02x}, "{spec.tag}: sizeof(SYMB)");
CMPBE_STATIC_ASSERT(sizeof(cmpbe_chunk_EBIN) == 0x{spec.expected_ebin_size:02x}, "{spec.tag}: sizeof(EBIN)");
CMPBE_STATIC_ASSERT(sizeof(cmpbe_chunk_CBLE) == 0x{spec.expected_cble_size:02x}, "{spec.tag}: sizeof(CBLE)");
CMPBE_STATIC_ASSERT(sizeof(cmpbe_chunk_CMMN) == 0x{spec.expected_cmmn_size:02x}, "{spec.tag}: sizeof(CMMN)");
CMPBE_STATIC_ASSERT(sizeof(cmpbe_chunk_DBUG) == 0x{spec.expected_dbug_size:02x}, "{spec.tag}: sizeof(DBUG)");
CMPBE_STATIC_ASSERT(sizeof(cmpbe_chunk_CVER) == 0x{spec.expected_cver_size:02x}, "{spec.tag}: sizeof(CVER)");
CMPBE_STATIC_ASSERT(sizeof(cmpbe_chunk_CGEO) == 0x{spec.expected_cgeo_size:02x}, "{spec.tag}: sizeof(CGEO)");
CMPBE_STATIC_ASSERT(sizeof(cmpbe_chunk_CXFB) == 0x{spec.expected_cxfb_size:02x}, "{spec.tag}: sizeof(CXFB)");
CMPBE_STATIC_ASSERT(sizeof(cmpbe_chunk_SPDf) == 0x{spec.expected_spdf_size:02x}, "{spec.tag}: sizeof(SPDf)");
CMPBE_STATIC_ASSERT(sizeof(cmpbe_chunk_VLKN) == 0x{spec.expected_vlkn_size:02x}, "{spec.tag}: sizeof(VLKN)");
CMPBE_STATIC_ASSERT(sizeof(cmpbe_chunk_FNMD) == 0x{spec.fnmd_size:02x}, "{spec.tag}: sizeof(FNMD)");
CMPBE_STATIC_ASSERT(sizeof(cmpbe_chunk_MBS2) == 0x{spec.expected_mbs2_size:02x}, "{spec.tag}: sizeof(MBS2)");

#undef CMPBE_STATIC_ASSERT

#ifdef __cplusplus
}}
#endif

#endif /* {guard} */
"""


def render_umbrella_header() -> str:
    return """/* Auto-generated by scripts/gen_cmpbe_chunks.py -- DO NOT EDIT BY HAND.
 * Version-dispatching umbrella header for Mali cmpbe MBS2 C chunk layouts.
 *
 * Select a layout by defining CMPBE_CHUNKS_VERSION before including this header:
 *   -DCMPBE_CHUNKS_VERSION=38  -> r38p1 (SYMB=0xc0, EBIN=0x68, SPDf=0x28, CXFB=0x18, no VRSM)
 *   -DCMPBE_CHUNKS_VERSION=44  -> r44p1 (SYMB=0xc8, EBIN=0x68 +reserved, SPDf=0x28, CXFB=0x18, +VRSM)
 *   -DCMPBE_CHUNKS_VERSION=49  -> r49p1 (CXFB=0x08 without CXFE)
 *   -DCMPBE_CHUNKS_VERSION=54  -> r54p1 / r54p3 (EBIN=0x70 +SLOC, SPDf=0x20, VLKN=0x10, FNMD=0x50)
 *   -DCMPBE_CHUNKS_VERSION=55  -> r55p0 malioc (default when unspecified)
 *
 * Backwards compatibility: defining CMPBE_LAYOUT_R54P3 without CMPBE_CHUNKS_VERSION
 * selects CMPBE_CHUNKS_VERSION=54.
 */

#ifndef CMPBE_CHUNKS_H
#define CMPBE_CHUNKS_H

#define CMPBE_CHUNKS_VERSION_R32P1 32
#define CMPBE_CHUNKS_VERSION_R38P1 38
#define CMPBE_CHUNKS_VERSION_R44P1 44
#define CMPBE_CHUNKS_VERSION_R49P1 49
#define CMPBE_CHUNKS_VERSION_R54P1 54
#define CMPBE_CHUNKS_VERSION_R54P3 54
#define CMPBE_CHUNKS_VERSION_R55P0 55

#ifndef CMPBE_CHUNKS_VERSION
#  ifdef CMPBE_LAYOUT_R54P3
#    define CMPBE_CHUNKS_VERSION CMPBE_CHUNKS_VERSION_R54P3
#  else
#    define CMPBE_CHUNKS_VERSION CMPBE_CHUNKS_VERSION_R55P0
#  endif
#endif

#if CMPBE_CHUNKS_VERSION == CMPBE_CHUNKS_VERSION_R32P1
#  include "generated/cmpbe_chunks/cmpbe_chunks_r32p1.h"
#elif CMPBE_CHUNKS_VERSION == CMPBE_CHUNKS_VERSION_R38P1
#  include "generated/cmpbe_chunks/cmpbe_chunks_r38p1.h"
#elif CMPBE_CHUNKS_VERSION == CMPBE_CHUNKS_VERSION_R44P1
#  include "generated/cmpbe_chunks/cmpbe_chunks_r44p1.h"
#elif CMPBE_CHUNKS_VERSION == CMPBE_CHUNKS_VERSION_R49P1
#  include "generated/cmpbe_chunks/cmpbe_chunks_r49p1.h"
#elif CMPBE_CHUNKS_VERSION == CMPBE_CHUNKS_VERSION_R54P1
#  include "generated/cmpbe_chunks/cmpbe_chunks_r54p1.h"
#elif CMPBE_CHUNKS_VERSION == CMPBE_CHUNKS_VERSION_R55P0
#  include "generated/cmpbe_chunks/cmpbe_chunks_r55p0.h"
#else
#  error "Unsupported CMPBE_CHUNKS_VERSION (expected 32, 38, 44, 49, 54, or 55)"
#endif

#endif /* CMPBE_CHUNKS_H */
"""


def main() -> int:
    ap = argparse.ArgumentParser(description="Generate versioned cmpbe_chunks headers.")
    ap.add_argument("--repo-root", default=os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    ap.add_argument("--check", action="store_true", help="Fail if generated headers are out of date")
    args = ap.parse_args()

    out_dir = os.path.join(args.repo_root, "generated", "cmpbe_chunks")
    os.makedirs(out_dir, exist_ok=True)

    targets = [
        (os.path.join(out_dir, f"cmpbe_chunks_{s.tag}.h"), render_version_header(s))
        for s in VERSIONS
    ]
    targets.append((os.path.join(args.repo_root, "cmpbe_chunks.h"), render_umbrella_header()))

    stale = []
    for path, content in targets:
        if args.check:
            cur = open(path, "r").read() if os.path.exists(path) else None
            if cur != content:
                stale.append(path)
        else:
            with open(path, "w") as f:
                f.write(content)
            print(f"[OK] wrote {os.path.relpath(path, args.repo_root)}")

    if args.check:
        if stale:
            for p in stale:
                print(f"[STALE] {p}")
            return 1
        print(f"[OK] all {len(targets)} cmpbe_chunks headers are up to date")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
