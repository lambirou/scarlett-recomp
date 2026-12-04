"""Check whole-wave zero and pixel coverage using source-built guest shaders."""
import re
import struct
import subprocess
import sys
from pathlib import Path
from tempfile import TemporaryDirectory

from native_direct_container_check import patched_pixel, signature, signature_rows
from native_scalar_lds_check import sop1, vmove


def packed(lo, hi, narrow=False):
    move = 3 if narrow else 4
    wqm = 9 if narrow else 10
    # Both paths are scalar until the original coverage is restored.
    # Observe the actual expanded words and which direction EXECZ took.
    # The harness supplies zero in b0. The front end and DXIL optimizer
    # must still evaluate both words from runtime data at draw time.
    def xor_root_word(dst, root):
        return 0x80000000 | (0x12 << 23) | (dst << 16) | (root << 8) | dst
    seq = [sop1(move,20,126), sop1(3,4,255),lo, sop1(3,5,255),hi,
           xor_root_word(4,0), xor_root_word(5,1),
           sop1(3,10,128), sop1(3,11,128), sop1(3,12,129),
           sop1(wqm,126,4),0xbf880002,sop1(move,10,126),sop1(3,12,130),
           sop1(move,126,20)]
    # Byte-sized values remain exactly representable in the float target.
    seq += [vmove(0,10),vmove(1,11),vmove(2,12),vmove(3,10)]
    for v in (0,1,3):
        seq += [(0x16<<25) | (v<<17) | (v<<9) | (152 if v==3 else 128),
                (0x1b<<25) | (v<<17) | (v<<9) | 255,255]
    for v in range(4):
        seq += [0x7e000c00 | (v<<17) | (256+v)]
    return patched_pixel(len(seq),seq,constants=(0,2),wave32=narrow,export=(0xf800180f,0x03020100),
                         input_signature=((b"OSG1",signature(b"SV_Target",64)),))


def raster_program(limit=None, *, lower=None, cross=False):
    # Drop coverage where limit < SV_Position.x. In a surviving quad
    # the horizontal peer's coordinate must remain available, even if its
    # own coverage was dropped. An empty quad branches to EXP_NULL.
    seq=[sop1(4,12,126), sop1(10,126,126)]
    attributes=()
    if limit is None:
        # Perspective-center P1/P2 of attr3.z, followed by 0 > v5.
        p1=0xc8000000 | (5<<18) | (3<<10) | (2<<8)
        seq += [p1, p1 | (1<<16) | 1, 0x7c080000 | (5<<9) | 128]
        attributes=((6,0,15,3,0,0,0,0),)
        inputs, input_address, value = signature(b"TEXCOORD"), 2, 5
    else:
        threshold=struct.unpack("<I",struct.pack("<f",limit))[0]
        seq += [0x7c0200ff,threshold]
        inputs, input_address, value = signature(b"SV_Position",1), 1<<8, 0
    branches=[]
    def filter_and_test():
        seq.extend([0x8a8c6a0c, sop1(10,126,12)])
        branches.append(len(seq))
        seq.append(0)
    filter_and_test()
    if lower is not None:
        assert limit is not None
        seq += [0x7c0800ff,struct.unpack("<I",struct.pack("<f",lower))[0]]
        filter_and_test()
    seq += [vmove(2,250), 0xff040000 | ((0x141 if cross else 0xb1)<<8) | value,sop1(4,126,12)]
    if limit is None:
        # The interpolator may round the fractional input by one ULP. Move
        # it onto a coarser float grid before the bit-exact color comparison.
        seq += [(3<<25) | (2<<17) | (2<<9) | 255, 0x41800000]
    for branch in branches:
        seq[branch] = 0xbf880000 | (len(seq)+3-(branch+1))  # after color export and END
    return patched_pixel(len(seq),seq,input_address=input_address,attributes=attributes,
                         input_signature=((b"ISG1",inputs),(b"OSG1",signature(b"SV_Target",64))),
                         export=(0xf800180f,0x02020202),tail=(0xf8001890,0x80808080,0xbf810000))


def loop_exec_select(exec_on_true, *, clobber_high=False):
    prefix = [sop1(10, 126, 126), 0xb0100002]  # WQM; s16 = 2.
    true_word, false_word = (126, 128) if exec_on_true else (128, 126)
    loop = [0xbf068000, 0x85a40000 | (false_word << 8) | true_word]  # s0 == 0, then select s[36:37].
    if clobber_high:
        loop.append(sop1(3, 37, 128))
    loop += [0xd5010002, 244 | (246 << 9) | (36 << 18),  # v2 = mask bit ? 4.0 : 2.0.
             0xb790ffff, 0xbf078010]  # Decrement s16; loop while nonzero.
    loop.append(0xbf850000 | ((-len(loop) - 1) & 0xffff))
    code = prefix + loop
    return patched_pixel(len(code), code, constants=(0, 1), export=(0xf800180f, 0x02020202),
                         input_signature=((b"OSG1", signature(b"SV_Target", 64)),))


def quad_mask(word):
    return sum(15<<shift for shift in range(0,32,4) if word & (15<<shift))


def empty_exec_exit(*, keep=False, wrong_mask=False, intersect=False, from_result=False):
    # The fixture's b0 is zero. XOR with one for the branch that exports.
    prefix = [0x890c8100 if keep else sop1(3,12,0)]
    if from_result:
        prefix += [0x870c0c0c, 0xbf840000]  # s_and_b32 s12,s12,s12; s_cbranch_scc0
    else:
        prefix += [0xbf06800c, 0xbf850000]  # s_cmp_eq_u32 s12,0; s_cbranch_scc1
    branch = len(prefix) - 1
    prefix += [vmove(2,242)]
    prefix[branch] |= len(prefix) + 3 - (branch + 1)
    tail = [0x877e0c7e] if intersect else []  # s_and_b32 exec_lo,exec_lo,s12
    tail += [sop1(3,126,13 if wrong_mask else 12), 0xf8001890, 0, 0xbf810000]
    return patched_pixel(len(prefix),prefix,wave32=True,constants=(0,1),tail=tail,
                         input_signature=((b"OSG1",signature(b"SV_Target",64)),),
                         export=(0xf800180f,0x02020202))


def entry_filter_exit(limit, *, clobber=False, interpolated=False, narrow=True):
    color = 5 if interpolated else 2
    position = 2 if interpolated else 0
    move, wqm = (3, 9) if narrow else (4, 10)
    mask_and = 0x877e0000 if narrow else 0x87fe0000
    and_not = 0x8a0c7e0c if narrow else 0x8a8c7e0c
    prefix = [sop1(move,12,126), sop1(wqm,126,126), sop1(move,20,126), vmove(color,242)]
    if clobber:
        prefix += [sop1(3,20 if narrow else 21,128)]
    prefix += [0x7c2200ff | position << 9, struct.unpack("<I",struct.pack("<f",limit))[0], and_not, 0xbf840000]
    branch = len(prefix) - 1
    prefix += [sop1(wqm,14,12), mask_and | 0x0e14]  # EXEC = saved EXEC & WQM(coverage).
    if interpolated:
        p1 = 0xc8000000 | color << 18 | 3 << 10 | 2 << 8
        prefix += [p1, p1 | 1 << 16 | 1]
    else:
        prefix += [sop1(3,20,244), vmove(color,20)]  # saved EXEC register now holds numeric data
    prefix += [mask_and | 0x0c7e]  # EXEC &= coverage for color.
    prefix[branch] |= len(prefix) + 3 - (branch + 1)
    tail = [mask_and | 0x0c7e, sop1(move,126,12), 0xf8001890, 0, 0xbf810000]
    inputs = signature(b"SV_Position",1)
    attributes = ()
    if interpolated:
        inputs = signature_rows([(b"SV_Position",1,3,0,15),(b"TEXCOORD",0,3,1,15)])
        attributes = ((6,1,15,3,0,0,0,0),)
    return patched_pixel(len(prefix),prefix,wave32=narrow,tail=tail,input_address=(1<<8)|(2 if interpolated else 0),
                         attributes=attributes,input_signature=((b"ISG1",inputs),
                                          (b"OSG1",signature(b"SV_Target",64))),
                         export=(0xf800180f,color*0x01010101))


def material_texture_filter(*, take=True, x_gate=True, wrong_exec=False, stale_mask=False):
    coverage, saved, expanded, texel = 12, 22, 14, 5
    seq = [sop1(3, coverage, 126), sop1(9, 126, 126), sop1(3, 20, 126), vmove(texel, 128),
           0x7c2200ff, 0x40d00000, 0x8a0c7e0c, 0xbf840000,  # Drop x > 6.5 at entry.
           sop1(9, expanded, coverage), 0x877e0e14, sop1(3, 9, 128),
           0xbf068000, 0xbf840000 if take else 0xbf850000]  # Uniform compare with b0 = 0.
    entry_empty, bypass = 7, len(seq) - 1
    seq += [0xf40c0404, 0xfa000000,                     # Texture descriptor from table s8.
            0x7e060f00, 0x7e080f01,                     # uint2(SV_Position.xy)
            0xf0000108, 0x00040503,                     # image_load v5, v[3:4], s[16:23]
            0x7c020af2,                                  # VCC: 1.0 < v5
            0xd4060000 | saved, 256 | (242 if x_gate else 128) << 9,  # s22: x >= 1.0 (or zero)
            0x8716166a, sop1(0x3c, saved, saved), 0x8a0c7e0c, 0xbf840000]
    material_empty = len(seq) - 1
    seq += [sop1(9, expanded, coverage), 0x877e0e7e,
            sop1(9, expanded, coverage), 0x877e0e00 | (20 if wrong_exec else saved)]
    seq[bypass] |= len(seq) - bypass - 1
    seq += [0x06000000 | texel << 17 | texel << 9 | 244]  # v5 += 2.0 after the join.
    if stale_mask:
        seq += [vmove(texel, saved)]
    seq += [0x877e0c7e]
    for branch in (entry_empty, material_empty):
        seq[branch] |= len(seq) + 3 - branch - 1
    tail = [0x877e0c7e, sop1(3, 126, coverage), 0xf8001890, 0, 0xbf810000]
    return patched_pixel(len(seq), seq, wave32=True, tail=tail, input_address=3 << 8,
                         root_inputs=((0, 0, 1, 0, 0), (3, 0, 1, 0, 8)),
                         input_signature=((b"ISG1", signature(b"SV_Position", 1)),
                                          (b"OSG1", signature(b"SV_Target", 64))),
                         export=(0xf800180f, texel * 0x01010101))


def selected_texture_filter(threshold, *, take=True, scalar_kill=False, wrong_exec=False,
                            packed=False, packed_high=False, clobber_barycentric=False, implicit=False, vcc_case=None,
                            conjunction=None, cndmask_terms=None, clobber_compare=False, quad_swizzle=None,
                            bitmode_swizzle=False, swizzle_in_arm=False, implicit_in_arm=False,
                            scc_in_arm=False, foreign_arm_entry=False, continuation=(), interpolated=False):
    coverage, saved, expanded, scratch = 12, 24, 14, 22
    x, y = (2, 3) if packed or interpolated else (0, 1)
    texel = 8
    cmpx = 0x7c2200ff | x << 9
    seq = [sop1(3, coverage, 126), sop1(9, 126, 126), sop1(3, 20, 126),
           cmpx, 0x40d00000, 0x8a0c7e0c, 0xbf840000,  # Drop x > 6.5 at entry.
           sop1(9, expanded, coverage), 0x877e0e14,
           sop1(3, 9, 128), sop1(3, 2, 128 if scalar_kill else 129),
           vmove(6, 128), vmove(7, 128), vmove(texel, 128)]
    if packed:
        seq += [0xba800881, 3]  # MODE[3:2] = FP16 round toward zero.
    seq += [0xbf068000, 0xbf840000 if take else 0xbf850000]
    entry_empty, bypass = 6, len(seq) - 1
    seq += [sop1(3, saved, 126)]
    if clobber_barycentric:
        seq += [vmove(0, 128)]
    seq += [cmpx, struct.unpack("<I", struct.pack("<f", threshold))[0],
            0xbf880000]  # EXECZ bypasses the second filter when x <= threshold on every participating lane.
    selected_empty = len(seq) - 1
    seq += [0xf40c0404, 0xfa000000, 0x7e0c0f00 | x, 0x7e0e0f00 | y,
            0xf0000108, 0x00040006 | texel << 8,
            0xbf068002,                                  # scalar kill condition, s2 == 0
            0x8516807e, 0x7c0200f2 | texel << 9, 0x88166a16,  # s22 = (SCC ? EXEC : 0) | (1.0 < texel)
            sop1(0x3c, scratch, scratch), 0x8a0c7e0c, 0xbf840000]
    material_empty = len(seq) - 1
    seq += [sop1(9, expanded, coverage), 0x877e0e7e,
            sop1(9, expanded, coverage), 0x877e0e16]
    seq[selected_empty] |= len(seq) - selected_empty - 1
    seq += [sop1(9, expanded, coverage), 0x877e0e00 | (20 if wrong_exec else saved)]
    seq[bypass] |= len(seq) - bypass - 1
    attributes = ()
    inputs = signature(b"SV_Position", 1)
    if interpolated:
        attributes = ((6, 1, 15, 3, 0, 0, 0, 0),)
        inputs = signature_rows([(b"SV_Position", 1, 3, 0, 15), (b"TEXCOORD", 0, 3, 1, 15)])
    color = 2
    if vcc_case or conjunction is not None:
        compare_source = 256 + x if vcc_case == "varying" else 30
        mask_source = 28 if vcc_case == "wrong_mask" else 29
        if implicit_in_arm:
            seq += [0xf40c0404, 0xfa000000,                              # Texture at s[4:11].
                    sop1(3, 32, 128), sop1(3, 33, 255), 0x00fff000,       # Point sampler at s[32:35].
                    sop1(3, 34, 255), 0x04000000, sop1(3, 35, 128)]
            fall = [vmove(6, 255), 0x3f300000, vmove(7, 255), 0x3f400000,
                    0xf0800108, 0x01040006 | color << 8]
            taken = [vmove(color, 246)]
        elif implicit:
            fall = [vmove(6, 255), 0x3f300000]   # Texel (5,1) center.
            taken = [vmove(6, 255), 0x3f100000]  # Texel (4,1) center.
        else:
            fall, taken = [vmove(color, 244)], [vmove(color, 246)]
        if scc_in_arm:
            if foreign_arm_entry:
                seq += [0xbf068000, 0xbf850004]  # Enter the fallthrough arm without the local scalar compare.
            seq += [0x891eff00, 0x3f800000 if vcc_case == "nonzero" else 0,
                    0xbf06801e, 0xbf850000 | (len(fall) + 1)]
        elif vcc_case in ("exec_select", "exec_select_false", "exec_select_clobber"):
            seq += [sop1(3, 30, 255), 0xffffffff if vcc_case == "exec_select_false" else 0xffff,
                    0xb49effff, 0x851d807e, vmove(31, 128)]  # s29 = (s30 == 0xffff) ? EXEC : 0.
            if vcc_case == "exec_select_clobber":
                seq += [sop1(3, 29, 128)]
        elif conjunction is None:
            seq += [0x891eff00, 0x3f800000 if vcc_case == "nonzero" else 0,  # s30 = b0 ^ literal.
                    0xd402001d, compare_source | 128 << 9]                       # V_CMP_EQ_F32 s29, s30, 0.
        else:
            first, second = conjunction
            seq += [0xbf068000, 0xbf850001, 0xbf800000,                    # Earlier uniform split before mask block.
                    0x891eff00, 0 if first else 0x3f800000,
                    0x891fff00, 0 if second else 0x3f800000,
                    0xd402006a, compare_source | 128 << 9,                 # VCC = s30 == 0.0
                    0xd402001d, 31 | 128 << 9,                             # s29 = s31 == 0.0
                    0x871d1d6a]                                           # s29 = VCC & s29
        if not scc_in_arm:
            seq += [0x876a007e | mask_source << 8, 0xbf870000 | (len(fall) + 1)]  # VCC = EXEC & s29, VCCNZ.
        seq += [*fall, 0xbf820000 | len(taken), *taken]
    if cndmask_terms is not None:
        lt, ge = cndmask_terms
        seq += [vmove(color, 128), 0x891eff00, 0xbf800000 if lt else 0x3f800000,
                0x891fff00, 0x3f800000 if ge else 0xbf800000,
                0xd4010006, 30 | 128 << 9]  # V_CMP_LT_F32 s6,s30,0.
        if clobber_compare:
            seq += [sop1(3, 6, 128)]
        seq += [0xd406001d, 31 | 128 << 9,                           # V_CMP_GE_F32 s29,s31,0.
                0xd5010000 | color, 244 | 246 << 9 | 6 << 18,        # V_CNDMASK vColor,2.0,4.0,s6.
                0x876a1d7e, 0xbf870002,                             # VCC = EXEC & s29, VCCNZ.
                0x06000000 | color << 17 | color << 9 | 242,         # Fallthrough adds 1.0.
                0xbf820001, 0xbf800000]
    if quad_swizzle is not None:
        swizzle = [0xd8d40055 if bitmode_swizzle else 0xd8d48055, color << 24 | 4]
        skip = 3 if swizzle_in_arm else 1
        if swizzle_in_arm:
            seq.append(vmove(color, 244))  # The untouched edge keeps 2.0.
        seq += [vmove(4, 256 + x), 0x891eff00, 0 if quad_swizzle else 0x3f800000,
                0xd402001d, 30 | 128 << 9, 0x876a1d7e, 0xbf870000 | skip,
                0x06000000 | 4 << 17 | 4 << 9 | 242]  # Scalar fallthrough adds 1.0 to x.
        seq += swizzle  # Quad mode selects lane 1 for all outputs.
    if packed:
        high = 0x100 if packed_high else 0
        seq += [*continuation, 0xd742000a, 0x00020080 | high,  # FP16 P1 v10, I, attr0.z
                0xd75a000b, 0x042a0280 | high]                # FP16 P2 v11, J, attr0.z, v10
        seq += [0x7e16170b, 0x877e0c7e]          # Widen the defined low half before restoring coverage.
        attributes = ((6, 1, 3, 0, 0, 2, 0, 0x1a),)
        inputs = signature_rows([(b"SV_Position", 1, 3, 0, 15), (b"TEXCOORD", 0, 6, 1, 7), (b"COLOR", 0, 6, 2, 15)])
        color = 11
    elif implicit:
        seq += [0xf40c0404, 0xfa000000,                                  # Rebind texture after the join.
                sop1(3, 28, 128), sop1(3, 29, 255), 0x00fff000,          # Point sampler at s[28:31].
                sop1(3, 30, 255), 0x04000000, sop1(3, 31, 128)]
        if not vcc_case and conjunction is None:
            seq += [vmove(6, 255), 0x3f100000]                            # Texel (4,1) center.
        seq += [vmove(7, 255), 0x3f400000,
                0xf0800108, 0x00e40006 | texel << 8,                   # Implicit Texture2D sample.
                0x7e000000, 0x877e0c7e]                               # V_NOP has no SGPR operand.
        color = texel
    elif continuation:
        seq += [*continuation, 0x877e0c7e]
    elif vcc_case or conjunction is not None or cndmask_terms is not None or quad_swizzle is not None:
        seq += [0x877e0c7e]
    else:
        seq += [0x877e0c7e, vmove(color, 244)]
    for branch in (entry_empty, material_empty):
        seq[branch] |= len(seq) + 3 - branch - 1
    tail = [0x877e0c7e, sop1(3, 126, coverage), 0xf8001890, 0, 0xbf810000]
    return patched_pixel(len(seq), seq, wave32=True, tail=tail,
                         input_address=(3 << 8) | (2 if packed or interpolated else 0),
                         root_inputs=((0, 0, 1, 0, 0), (3, 0, 1, 0, (256 if packed else 0) | 8)),
                         attributes=attributes, input_signature=((b"ISG1", inputs), (b"OSG1", signature(b"SV_Target", 64))),
                         export=(0xf800180f, color * 0x01010101))


def filtered_nested_exec(*, fast=False, shared_restore=False, wrong_restore=False):
    # Outside x > 2 preserve the incoming color. Inside EXEC, a uniform
    # scalar condition can bypass the nested partition with color 0.5.
    arm = [vmove(2, 244), sop1(3, 50, 126), 0x7c2200f4]
    outer_skip = len(arm)
    arm += [0xbf880000, 0xbf068009]  # EXECZ, then compare s9 == 0.
    scalar_skip = len(arm)
    arm += [0xbf840000 if fast else 0xbf850000, vmove(2, 240)]
    scalar_join = len(arm)
    arm.append(0xbf820000)

    def forward_branch(branch):
        arm[branch] |= len(arm) - branch - 1

    forward_branch(scalar_skip)
    parent = 51
    child = parent
    if shared_restore:
        # Keep x > 5 OR y > 1. VCC and s52 each contribute a distinct subset.
        arm += [0x7c0200ff, 0x40a00000, 0xd4010034, 242 | (257 << 9),
                0x8834346a, sop1(0x3c, parent, 52)]
        parent_skip = len(arm)
        arm.append(0xbf880000)
        child = 53
        # Select x > 4 inside the narrowed parent, then run its complement.
        arm += [sop1(3, child, 126), 0x7c2200f6]
    else:
        arm += [0x7c0200f6, sop1(0x3c, parent, 106)]
    then_skip = len(arm)
    arm += [0xbf880000, vmove(2, 246)]
    forward_branch(then_skip)
    arm.append(0x8a7e7e00 | child)  # EXEC = saved child EXEC & ~EXEC.
    else_skip = len(arm)
    arm += [0xbf880000, vmove(2, 242)]
    forward_branch(else_skip)
    if shared_restore:
        forward_branch(parent_skip)
    # The complement joins at the parent's restore without restoring s53.
    arm.append(sop1(3, 126, 54 if shared_restore and wrong_restore else parent))
    forward_branch(scalar_join)
    forward_branch(outer_skip)
    arm.append(sop1(3, 126, 54 if not shared_restore and wrong_restore else 50))
    return selected_texture_filter(3.0, continuation=arm)


def filtered_interpolation_after_restore(*, clobber_barycentric=False):
    selected = [vmove(5, 246)]
    if clobber_barycentric:
        selected.append(vmove(0, 128))
    # Start with v5 = 0. The narrowed x > 4 arm sets it to 4. All surviving
    # lanes interpolate TEXCOORD.z after restoring the original EXEC.
    arm = [vmove(5, 128), sop1(3, 50, 126), 0x7c2204f6,
           0xbf880000 | len(selected), *selected, sop1(3, 126, 50)]
    p1 = 0xc8000000 | (2 << 18) | (3 << 10) | (2 << 8)
    arm += [sop1(3, 125, 128), p1, p1 | (1 << 16) | 1,
            0x06000000 | (2 << 17) | (2 << 9) | 261]
    return selected_texture_filter(3.0, continuation=arm, interpolated=True)


def scheduled_uniform_vcc(*, taken=True, stale_mask=False, stale_vcc=False):
    seq = [sop1(3, 30, 242 if taken else 128),
           0xd403001d, 30 | 128 << 9,  # Old s29 comparison is the opposite of the reaching one.
           sop1(3, 30, 128 if taken else 242),
           0xd403001d, 30 | 128 << 9,  # V_CMP_LE_F32 s29, s30, 0.
           0x7c0200f6,                 # VCC = 4.0 < x.
           0xd5010002, 128 | 242 << 9 | 106 << 18]  # Use VCC for color independently of s29.
    if stale_mask:
        seq.append(sop1(3, 29, 128))
    seq.append(0x876a1d7e)              # VCC = EXEC & s29.
    if stale_vcc:
        seq.append(0x7c0200f4)          # Another VCC write intervenes before the branch.
    seq += [0xbf870001, 0x060404f4]    # VCCNZ skips adding 2.0 to v2.
    return selected_texture_filter(3.0, continuation=seq)


def filtered_linear_exec(*, wrong_restore=False):
    arm = [vmove(2, 244),
           0xd4010032, 246 | 256 << 9,  # s50 = 4.0 < x.
           sop1(0x3c, 51, 50)]
    skip = len(arm)
    arm += [0xbf880000, vmove(2, 242), sop1(3, 52, 126),
            0x7c2200ff, 0x40a00000,  # CMPX retains x > 5 without an EXECZ shortcut.
            vmove(2, 246), sop1(3, 126, 53 if wrong_restore else 52)]
    arm[skip] |= len(arm) - skip - 1
    arm.append(sop1(3, 126, 51))
    return selected_texture_filter(3.0, continuation=arm)


def filtered_combined_exec(*, clobber_compare=False):
    arm = [vmove(2, 244), 0xd4010032, 255 | 256 << 9, 0x40a00000,
           0xd4010033, 242 | 257 << 9]  # s50 = 5 < x, s51 = 1 < y.
    if clobber_compare:
        arm.append(sop1(3, 51, 128))
    arm += [0x88323332, 0x8935c132,          # s53 = ~(s50 | s51).
            sop1(0x3c, 52, 53), 0xbf880001, vmove(2, 246), sop1(3, 126, 52)]
    return selected_texture_filter(3.0, continuation=arm)


def filtered_shared_union(*, clobber_compare=False, wrong_restore=False):
    arm = [vmove(2, 244), 0xd4010032, 242 | 256 << 9,  # s50 = 1 < x.
           sop1(0x3c, 54, 50), 0xbf880000,
           0x7c0800ff, 0x40400000,                   # VCC = x < 3.
           0xd4010033, 255 | 256 << 9, 0x40a00000,  # s51 = 5 < x.
           0xd4010035, 242 | 257 << 9]              # s53 = 1 < y.
    if clobber_compare:
        arm.append(sop1(3, 51, 128))
    arm += [0x8833336a, 0x88333335,                 # s51 = VCC | s51 | s53.
            sop1(0x3c, 51, 51), 0xbf880001, vmove(2, 246)]
    arm[4] |= len(arm) - 5
    arm.append(sop1(3, 126, 55 if wrong_restore else 54))
    return selected_texture_filter(3.0, continuation=arm)


def filtered_scheduled_vcc_and(*, clobber_vcc=False):
    arm = [vmove(2, 244), 0xd4010032, 242 | 256 << 9,  # s50 = 1 < x.
           sop1(0x3c, 54, 50), 0xbf880000,
           0xd4010033, 255 | 256 << 9, 0x40800000,  # s51 = 4 < x.
           0x7c0202f2]                             # VCC = 1 < y.
    if clobber_vcc:
        arm.append(sop1(3, 106, 128))
    arm += [0x87356a33, vmove(30, 246),             # s53 = s51 & VCC, then an independent VGPR write.
            sop1(0x3c, 53, 53), 0xbf880001, vmove(2, 256 + 30)]
    arm[4] |= len(arm) - 5
    arm.append(sop1(3, 126, 54))
    return selected_texture_filter(3.0, continuation=arm)


def filtered_deferred_vcc_and(*, bypass=False, clobber=False):
    arm = [vmove(2, 244), 0xd4010032, 242 | 256 << 9,  # s50 = 1 < x.
           sop1(0x3c, 54, 50), 0xbf880000,
           0xd4010033, 255 | 256 << 9, 0x40800000]   # s51 = 4 < x.
    if bypass:
        arm += [0xbf068000, 0xbf840000]              # An edge bypasses the mask definition.
        bypass_branch = len(arm) - 1
    arm += [0x7c0202f2, 0x87356a33,                  # VCC = 1 < y, s53 = s51 & VCC.
            0xbf068000, 0xbf840001, vmove(30, 246)]  # Replace SCC, then reconverge.
    if clobber:
        arm.append(sop1(3, 53, 128))
    if bypass:
        arm[bypass_branch] |= len(arm) - bypass_branch - 1
    arm += [sop1(0x3c, 53, 53), 0xbf880001, vmove(2, 246), sop1(3, 126, 53)]
    arm[4] |= len(arm) - 5
    arm.append(sop1(3, 126, 54))
    return selected_texture_filter(3.0, continuation=arm)


def filtered_linear_vcc_complement(*, empty=False, wrong_restore=False, wrong_invert=False):
    arm = [vmove(2, 244), 0xd4010032, 242 | 256 << 9,   # s50 = 1 < x.
           sop1(0x3c, 54, 50), 0xbf880000,
           0xd4010033, 255 | 256 << 9, 0x41100000 if empty else 0x40400000,
           0x7c0c02f2,                               # VCC = y <= 1.
           0x8935c133, 0x8835356a, vmove(31, 128),    # s53 = ~s51 | VCC.
           0x8935c135 + (0x100 if wrong_invert else 0), vmove(30, 128),
           sop1(0x3c, 53, 53), sop1(3, 56, 255), 0x3f800000,
           vmove(2, 246), sop1(3, 126, 55 if wrong_restore else 53),
           0x06040438]                              # The scalar 1.0 is also written when the inner mask is empty.
    arm[4] |= len(arm) - 5
    arm.append(sop1(3, 126, 54))
    return selected_texture_filter(3.0, continuation=arm)


def filtered_typed_buffer_prefix(*, clobber_descriptor=False, read_xy=False, clobber_xy_descriptor=False):
    arm = [vmove(2, 129), 0xf4080104, 0xfa000020]     # Index 1, buffer SRD from table byte offset 32.
    if clobber_descriptor:
        arm.append(sop1(3, 5, 128))
    arm += [sop1(3, 50, 126), 0xe0002000, 0x80010202,  # Load X into its index VGPR before CMPX.
            0x7c220480, 0xbf880000]
    skip = len(arm) - 1
    if read_xy:
        if clobber_xy_descriptor:
            arm.append(sop1(3, 5, 128))
        arm += [vmove(3, 129), 0xe0042000, 0x80010203, vmove(2, 259)]  # Load XY through the same SRD and use Y.
    else:
        arm.append(vmove(2, 246))
    arm[skip] |= len(arm) - skip - 1
    arm.append(sop1(3, 126, 50))
    return selected_texture_filter(3.0, continuation=arm)


def filtered_local_readfirstlane(*, varying=False, clobber=False):
    source = 256 if varying else 58
    arm = [vmove(2, 244), vmove(56, 256), sop1(3, 58, 130),
           sop1(3, 50, 126), 0x7c2200f4, 0xbf880000,
           0x7e700c00 | source, 0x7e705738, 0x0e7070ff, 0x40000000,
           0x7e700f38]  # Convert, reciprocal, scale, truncate.
    if clobber:
        arm.append(vmove(56, 256))
    arm += [0x7e040538, 0x7e040c02]  # Read v56 through s2, then convert to the output color.
    arm[5] |= len(arm) - 6
    arm.append(sop1(3, 126, 50))
    return selected_texture_filter(3.0, continuation=arm)


def filtered_wave32_comparison(*, wrong_tree=False, wrong_neutral=False):
    def reduction(op, source, result, *, wait=False):
        # Save EXEC, intersect it with the exact coverage mask, and replace
        # excluded lanes by the neutral operand before reducing to lane zero.
        select = (193 if op == 0x26 else 128) if not wrong_neutral else 129
        base = op << 24 | 6 << 17 | 6 << 9
        tree = [0xde54c106, 0x93601206, 0x00092406]
        if wrong_tree:
            tree[2] ^= 0x400
        return [sop1(0x3d, 50, 193), 0x8733320c,
                *([0xbf8c3f70] if wait else []),
                0xd5010006, select | (256 + source) << 9 | 51 << 18,
                base | 233, tree[0], base | 233, tree[1], base | 233, tree[2],
                base | 250, 0xff094006, 0xd7780007, 0x02010106,
                base | 263, 0xd7600000 | result, 0x00010106,
                sop1(3, 126, 50)]

    arm = [vmove(2, 244), vmove(55, 256), *reduction(0x26, 55, 40), *reduction(0x28, 55, 41),
           vmove(75, 128), sop1(3, 52, 126), 0x7c220080, 0xbf880001,
           vmove(75, 256), sop1(3, 126, 52), *reduction(0x38, 75, 42, wait=True), vmove(2, 42)]
    return selected_texture_filter(3.0, continuation=arm)


def filtered_wave32_parking(*, logical_mask=False, use_mask=False, missing_save=False, vector_observer=False,
                            packed_high=False):
    arm = [vmove(2, 244), sop1(3, 2, 129)]
    if not logical_mask:
        arm.append(sop1(3, 29, 246))  # The restored scalar becomes 4.0 on the taken edge.
    test_vgpr = 3 if packed_high else 0
    arm += [sop1(3, 54, 126), 0x7c220080 | test_vgpr << 9, 0xbf880000]
    skip = len(arm) - 1
    arm += [0xd7610080, 2 | 128 << 9, 0xd7610080, 29 | 129 << 9,
            sop1(3, 2, 128), sop1(3, 29, 128)]
    if vector_observer:
        arm.append(vmove(30, 384))
    load = len(arm)
    arm += [0xd760001d, 384 | 129 << 9, 0xd7600002, 384 | 128 << 9]
    if not logical_mask:
        arm.append(vmove(2, 29))
    arm[skip] |= (load if missing_save else len(arm)) - skip - 1
    arm.append(sop1(3, 126, 54))
    if use_mask:
        arm.append(0x876a1d7e)  # Later full-wave VCC use of the restored logical mask.
    return selected_texture_filter(3.0, continuation=arm, vcc_case="exec_select" if logical_mask else None,
                                   packed=packed_high, packed_high=packed_high)


def filtered_wave32_bitfield(width, *, wrong_compare=False, wrong_pick=False):
    arm = [vmove(2, 244), sop1(3, 50, 126), 0x7c220080, 0xbf880000,
           vmove(77, 128 + width), vmove(76, 132),       # Width and start bit.
           0x7e08054d, 0xd763004c, 0x00029804,          # s4 = first width; v76 = BFM(s4, v76).
           0xbf079f04 if wrong_compare else 0xbf07a004,  # WIDTH != 32.
           0x8504807e,                                  # s4 = SCC ? EXEC : 0.
           0xd501004c, 0x00129880 if wrong_pick else 0x001298c1,
           0x7e08054c, vmove(2, 4)]                      # s4 = first selected bitfield.
    arm[3] |= len(arm) - 4
    arm.append(sop1(3, 126, 50))
    return selected_texture_filter(3.0, continuation=arm)


def filtered_active_readfirstlane(*, varying=False, clobber=False):
    source = 256 if varying else 30
    seq = [vmove(39, 256), vmove(41, 256), sop1(3, 30, 131),
           0x7e4e2200 | source,                  # Convert the low byte to float.
           0x0e524eff, 0x40000000,               # v41 = 2.0 * v39.
           vmove(39, 128)]
    if clobber:
        seq.append(vmove(41, 256))
    seq += [0x7eb40529, vmove(2, 90)]             # Read v41 from the first active lane.
    return selected_texture_filter(3.0, continuation=seq)


def filtered_comparison_sample(*, implicit=False):
    op = 40 if implicit else 47
    seq = [0xf40c0404, 0xfa000000,
           sop1(3, 28, 255), 0x08001012, sop1(3, 29, 255), 0x00fff000,
           sop1(3, 30, 255), 0x04000000, sop1(3, 31, 128),
           vmove(6, 240), vmove(7, 240), vmove(8, 240), vmove(2, 256),
           0xf0000108 | op << 18, 0x00e40206]
    return selected_texture_filter(3.0, continuation=seq)


def shared_exec_filter(*, second=False, wrong_save=False, complement_limit=None, wrong_complement=False,
                       scalar_read=None, varying_read=False, clobber_scalar_mask=False, move_read=False,
                       exact_tail=False, bad_exact=None):
    seq = [sop1(4,12,126), sop1(10,126,126), sop1(4,20,126),
           0x7c2200ff, 0x40d00000, 0x8a8c7e0c, 0xbf840000]
    empty = len(seq) - 1
    seq += [sop1(10,14,12), 0x87fe0e14, 0xbf068000, 0xbf850000 if second else 0xbf840000]
    choose = len(seq) - 1
    seq += [vmove(2,244), sop1(4,16,126), 0x7c2200ff, 0x40400000, 0xbf880000]
    first = len(seq) - 1
    body = len(seq)
    seq += [0x7d8a0080, 0xd4030016, 256 | 246 << 9,  # Compare x nonzero and x <= 4.0.
            0x8796166a, 0xd5010004, 128 | 129 << 9 | 22 << 18,
            0x7d8a0880, 0xd5010002, 128 | 246 << 9 | 106 << 18]
    restore = len(seq)
    seq += [sop1(4,126,16), 0xbf820000]
    leave = len(seq) - 1
    seq[choose] |= len(seq) - choose - 1
    seq += [vmove(2,242), sop1(4,18 if wrong_save else 16,126), 0x7c2c00ff, 0x40400000, 0xbf880000]
    other = len(seq) - 1
    seq += [0xbf820000 | ((body - (len(seq) + 1)) & 0xffff)]
    seq[first] |= (restore - first - 1) & 0xffff
    seq[other] |= (restore - other - 1) & 0xffff
    seq[leave] |= len(seq) - leave - 1
    empty_branches = [empty]
    if complement_limit is not None:
        seq += [0x7c0800ff, struct.unpack("<I", struct.pack("<f", complement_limit))[0],  # limit > x.
                0xd5010005, 128 | 193 << 9 | 106 << 18,                                     # v5 = keep ? -1 : 0.
                0x7d840ac1, 0xbf8c0000, 0x899ac16a, sop1(0x24,26,26), 0x8a8c7e0c, 0xbf840000]
        empty_branches.append(len(seq) - 1)
        seq += [sop1(10,14,12), 0x87fe0e7e, sop1(10,14,12), 0x87fe0e00 | (20 if wrong_complement else 26)]
    if scalar_read is not None:
        convert_source = 256 if varying_read else 30
        body = [0x7e080e00 | convert_source, 0x7e0c0504, 0x7e040c06]  # v4=uint(src), s6=first(v4), v2=float(s6).
        seq += [vmove(2,128), 0x891eff00, 0xbf800000 if scalar_read else 0x40000000,
                0xd401001c, 30 | 128 << 9,                        # V_CMP_LT_F32 s[28:29],s30,0.
                0x87ea1c7e, 0xbf870000 | len(body), *body]
        if clobber_scalar_mask:
            seq += [sop1(3,29,128)]
        broadcast = vmove(4, 130) if move_read else 0x7e080e1e
        body = [broadcast, 0x7e0c0504, 0x7e0a0c06, 0x06040505]  # Same uniform read, plus the first result.
        seq += [0x87ea1c7e, 0xbf870000 | len(body), *body]
    seq += [0x87fe0c7e]
    if exact_tail:
        arm = [vmove(2, 242)]  # v2 = 1.0 for the negative lanes.
        if bad_exact == "scalar_escape":
            arm += [sop1(3, 30, 244)]
        if bad_exact == "implicit":
            arm += [0xf0800108, 0x01040200]
        result_setup = sop1(3, 23, 128) if bad_exact == "compare_clobber" else vmove(8, 242)
        seq += [0x060800f5, 0xd4880016, 260 | 255 << 9, 0x1c,  # CLASS(v4 = x - 2.0, negative).
                result_setup, sop1(0x24, 28, 22), 0xbf880000 | len(arm), *arm,
                sop1(4, 126, 26 if bad_exact == "restore" else 28)]
        if bad_exact == "scalar_escape":
            seq += [vmove(2, 30)]
    for branch in empty_branches:
        seq[branch] |= len(seq) + 3 - branch - 1
    return patched_pixel(len(seq),seq,constants=(0,1),input_address=1<<8,
                         input_signature=((b"ISG1",signature(b"SV_Position",1)),
                                          (b"OSG1",signature(b"SV_Target",64))),
                         tail=(0x87fe0c7e,sop1(4,126,12),0xf8001890,0,0xbf810000),
                         export=(0xf800180f,0x02020202))


def check_packed_and_exact_exec(draw, compile_guest):
    target = (b"OSG1", signature(b"SV_Target", 64))
    position = (b"ISG1", signature(b"SV_Position", 1))

    def packed_color(code, **kwargs):
        return patched_pixel(len(code), code, export=(0xf8001c0f, 0x05050505), **kwargs)

    def fma(op, src):
        # Destination v5, operands (src, inline 1.0, inline 0).
        return [op | 5, src | (242 << 9) | (128 << 18)]

    low, high = fma(0xcc210000, 242), fma(0xcc220000, 244)
    def interleaved(src):
        return [0xd54b000c, src | (242 << 9) | (128 << 18)]  # v_fma_f32 v12,src,1,0

    expected = [(1.0, 2.0, 1.0, 2.0)] * 16
    for code in (low + high, high + low, low + interleaved(242) + high):
        draw(packed_color(code, input_signature=(target,)), expected)
    for code in (low, low + low, low + interleaved(261) + high, low + fma(0xcc220000, 261)):
        result = compile_guest(packed_color(code, input_signature=(target,)))
        assert result.returncode and "entry VGPR 5" in result.stderr, result.stderr

    # WQM -> exact -> WQM: the exact write to unallocated v4 has no old
    # helper value. Packed arithmetic observes only the eventual color.
    prefix = [sop1(4, 10, 126), sop1(10, 126, 126), sop1(4, 12, 126),
              sop1(4, 126, 10), vmove(4, 242), sop1(4, 126, 12)]
    tail = fma(0xcc210000, 260) + high + [sop1(4, 126, 10)]
    kwargs = dict(input_address=1 << 8, input_signature=(position, target))
    draw(packed_color(prefix + tail, **kwargs), expected)
    quad_read = [vmove(2, 250), 0xff04b104]  # DPP reads v4 from another quad lane
    result = compile_guest(packed_color(prefix + quad_read + tail, **kwargs))
    assert result.returncode and "entry VGPR 4" in result.stderr, result.stderr

    # CMPX compares 4.0 < SV_Position.x. Its read-only arm updates v2
    # only on the right half of the draw; all pixels export after restore.
    def cmpx(body):
        code = [vmove(2, 242), sop1(4, 10, 126), 0x7c2200f6,
                0xbf880000 | len(body), *body, sop1(4, 126, 10)]
        return patched_pixel(len(code), code, export=(0xf800180f, 0x02020202), **kwargs)

    draw(cmpx([vmove(2, 244)]), [(1.0 + (lane % 8 >= 4),) * 4 for lane in range(16)])
    result = compile_guest(cmpx(quad_read))
    assert result.returncode and "graphics branch on a wave mask" in result.stderr, result.stderr


# Cross-quad EXECZ (#2907). A region term (axis, "le"|"ge", value) keeps the lanes with
# SV_Position.axis <= value or >= value; the compare sets VCC for the lanes it removes.
def term_compare(axis, op, value):
    return [(0x7c020000 if op=="le" else 0x7c080000) | ({"x":0,"y":1}[axis]<<9) | 255,
            struct.unpack("<I",struct.pack("<f",value))[0]]


def cross_quad_program(limit, terms, *, base="survivors", region=(sop1(3,14,130),),
                       extra_limit=None, take_filter=False, incomplete_skip=False, narrow=False,
                       cmpx_gate=False, restore_source=20):
    # Exact coverage drops pixels where limit < x. The EXECZ region runs under
    # WQM of a mask taken from the survivors or from the whole-quad EXEC and
    # narrowed by the terms, and writes only a scalar. After exact coverage is
    # restored every survivor exports that scalar, so a quad with no bit in the
    # mask still observes whether the wave took the branch.
    move, wqm = (3,9) if narrow else (4,10)
    andn2 = 0x8a000000 if narrow else 0x8a800000
    filter_coverage = andn2 | 0x0c6a0c
    seq=[sop1(move,12,126), sop1(wqm,126,126), *term_compare("x","le",limit), filter_coverage]
    if extra_limit is not None:
        update = [*term_compare("x","le",extra_limit), filter_coverage]
        if cmpx_gate:
            seq += [sop1(move,20,126), 0x7c2200f6, 0xbf880000 | len(update),  # CMPX 4.0 < SV_Position.x
                    *update, sop1(move,126,restore_source)]
        else:
            seq += [0xbf068000,  # s_cmp_eq_u32 s0, 0
                    (0xbf840000 if take_filter else 0xbf850000) | (len(update) - int(incomplete_skip)), *update]
    seq += [sop1(3,14,129)]  # s14 = 1
    for k,term in enumerate(terms):
        source=16 if k else (12 if base=="survivors" else 126)
        seq += [*term_compare(*term), andn2 | 0x106a00 | source]  # s[16:17] = source & ~VCC
    seq += [sop1(wqm,126,16)]
    branch=len(seq)
    seq += [0, *region]                                    # s_cbranch_execz to the restore; s14 = 2
    seq[branch] = 0xbf880000 | (len(seq)-(branch+1))
    seq += [sop1(move,126,12), vmove(1,14), 0x7e000c00 | (1<<17) | 257]
    return patched_pixel(len(seq),seq,input_address=3<<8,wave32=narrow,
                         constants=(0,1) if extra_limit is not None and not cmpx_gate else None,
                         input_signature=((b"ISG1",signature(b"SV_Position",1)),(b"OSG1",signature(b"SV_Target",64))),
                         export=(0xf800180f,0x01010000))


def position(lane):
    return (lane%8+0.5, lane//8+0.5)


def cross_quad_reference(limit, terms, quads, vote, *, base="survivors"):
    """Pixels of cross_quad_program: (x, x, s14, s14) for survivors, the clear value elsewhere.

    `quads` holds the measured desktop quads of the draw: (wave, ((lane, helper), ...)). vote="wave" is the
    lowering: EXEC at the branch is the WQM expansion of the mask, so a quad votes when any of its lanes, helpers
    included, holds a mask bit, and the branch is taken once per measured wave. The negative controls:
    vote="plain" sees only non-helper lanes (a wave vote without the quad OR), vote="survivors" only surviving
    pixels, and vote="quad" lets each quad decide alone."""
    keep=lambda lane: all((position(lane)[a=="y"]<=v) if op=="le" else (position(lane)[a=="y"]>=v)
                          for a,op,v in terms)
    survives=lambda lane, helper: not helper and position(lane)[0]<=limit
    def bit(lane, helper):
        if base=="survivors" and not survives(lane,helper):
            return False
        if vote=="plain" and helper or vote=="survivors" and not survives(lane,helper):
            return False
        return keep(lane)
    voted={(w if vote!="quad" else (w,lanes)) for w,lanes in quads if any(bit(*l) for l in lanes)}
    pixels=[(-1.0,)*4]*16
    for w,lanes in quads:
        flag=2.0 if (w if vote!="quad" else (w,lanes)) in voted else 1.0
        for lane,helper in lanes:
            if survives(lane,helper):
                pixels[lane]=(position(lane)[0],position(lane)[0],flag,flag)
    return pixels


def desktop_quads(work, raster, sdk, backend, vs):
    """Measure the quads and waves of the 8x2 draw with HLSL pixel stages on the same draw.

    Wave operations leave helper lanes out, so each covered pixel reports its wave (the smallest covered id in
    it), the ids of its three quad peers and whether each peer is a helper (IsHelperLane, SM 6.6)."""
    reads={"ids": ("ps_6_0","float4(WaveActiveMin(id),QuadReadAcrossX(id),QuadReadAcrossY(id),"
                            "QuadReadAcrossDiagonal(id))"),
           "helpers": ("ps_6_6","float4(WaveGetLaneCount(),QuadReadAcrossX(h),QuadReadAcrossY(h),"
                                "QuadReadAcrossDiagonal(h))")}
    data={}
    for key,(profile,value) in reads.items():
        source, ps, out = work/f"{key}.hlsl", work/f"{key}.cso", work/f"{key}.bin"
        source.write_text("float4 main(float4 p:SV_Position):SV_Target {uint id=uint(p.y)*8u+uint(p.x);"
                          f"uint h=IsHelperLane()?1u:0u; return {value};}}" if profile=="ps_6_6" else
                          "float4 main(float4 p:SV_Position):SV_Target {uint id=uint(p.y)*8u+uint(p.x);"
                          f"return {value};}}")
        subprocess.run([Path(sdk)/"dxc.exe","-T",profile,"-Fo",ps,source],check=True)
        result=subprocess.run([raster,backend,"--startup-pixel-dump",vs,ps,"8","2",out],capture_output=True,text=True)
        if result.returncode==77: sys.exit(77)
        assert result.returncode==0,(result.stdout,result.stderr)
        values=struct.unpack("<64f",out.read_bytes())
        data[key]=[values[4*i:4*i+4] for i in range(16)]
    quads, widths = {}, set()
    for lane in range(16):
        if data["ids"][lane]==(-1.0,)*4:
            continue  # not covered: the clear value
        wave,*peers=(int(v) for v in data["ids"][lane])
        width,*helpers=(int(v) for v in data["helpers"][lane])
        widths.add(width)
        members=((lane,False),*((p,bool(h)) for p,h in zip(peers,helpers)))
        assert len({m[0] for m in members})==4 and all(position(p)[0]//2==position(lane)[0]//2 and
                                                       position(p)[1]//2==position(lane)[1]//2 for p,_ in members),\
            ("a desktop quad is not the aligned 2x2 block",lane,members)
        quads.setdefault((wave,frozenset(members)),set()).add(lane)
    assert len(widths)==1,widths
    for (wave,members),lanes in quads.items():
        # Every covered lane of a quad reports the same quad, and its smallest covered lane names a wave.
        assert lanes=={l for l,h in members if not h},(wave,members,lanes)
    return [(w,tuple(sorted(m))) for w,m in quads], widths.pop()


VERTEX={"full": "float4 main(uint i:SV_VertexID):SV_Position {return float4(i==1?3:-1,i==2?3:-1,0,1);}",
        # Covers the pixels with x + y < 5.5, so the quad at x = 4..5 has one covered lane, (4,0).
        "diagonal": "float4 main(uint i:SV_VertexID):SV_Position {"
                    "return float4(i==0?-0.25:(i==1?0.5:-5),i==0?-1.5:(i==1?1.5:0),0,1);}"}
# (vertex, limit, terms, base): one quad's survivors hold the mask; a wider mask; an empty wave; a mask in
# covered quads without survivors (WQM before the filter); the same from the survivors; and masks that only
# the diagonal, horizontal or vertical helper of the one covered lane (4,0) holds.
CASES=(("full",6.5,(("x","le",1.0),),"survivors"), ("full",9,(("x","le",4.5),),"survivors"),
       ("full",6.5,(("x","le",-1.0),),"survivors"), ("full",3.5,(("x","ge",4.5),),"wqm"),
       ("full",3.5,(("x","ge",4.5),),"survivors"),
       ("diagonal",4.5,(("x","ge",5.0),("y","ge",1.0)),"wqm"),
       ("diagonal",4.5,(("x","ge",5.0),("y","le",1.0)),"wqm"),
       ("diagonal",4.5,(("x","ge",4.0),("x","le",5.0),("y","ge",1.0)),"wqm"))


def ir_main(dump):
    """Without a GPU: the vote's three quad reads and the wave vote come before any conditional branch, where
    every lane of the quad, helpers included, still runs them (quad operations need quad-uniform control flow).

    The patterns follow the frontend's current text form (immediate i8 operands, attributes written inline on
    the declaration); a change to that form, for example attribute groups, needs these patterns updated."""
    with TemporaryDirectory() as tmp:
        blob=Path(tmp)/"cross.bin"
        blob.write_bytes(cross_quad_program(6.5,(("x","le",1.0),)))
        result=subprocess.run([dump,blob],capture_output=True,text=True)
        assert result.returncode==0,result.stderr
        body=result.stdout[result.stdout.index("define void @main"):]
        first_branch=body.index("\n  br i1 ")  # the first conditional branch: the vote's own
        quad=[m.group(1) for m in re.finditer(r"@dx\.op\.quadOp\.i32\(i32 123, i32 %\w+, i8 (\d)\)",body)]
        vote=[m.start() for m in re.finditer(r"@dx\.op\.waveAnyTrue\(i32 113, i1 %\w+\)",body)]
        assert sorted(quad)==["0","1","2"] and len(vote)==1,(quad,vote)
        assert all(m.start()<first_branch for m in re.finditer(r"call \w+ @dx\.op\.(quadOp|waveAnyTrue)",body)),body
        # The same attributes as DXC gives the HLSL intrinsics.
        for declaration in ("declare i32 @dx.op.quadOp.i32(i32, i32, i8) nounwind\n",
                            "declare i1 @dx.op.waveAnyTrue(i32, i1) nounwind\n"):
            assert declaration in result.stdout,(declaration,result.stdout)
        print("cross-quad EXECZ IR: QuadReadAcrossX/Y/Diagonal and WaveActiveAnyTrue before the first branch")

        # A uniform root constant skips the second filter. The coverage value
        # used by the vote must come from the right predecessor, and all lanes
        # of either quad have reconverged before looking at the other lanes.
        for narrow, gated in ((False,False),(True,False),(True,True)):
            blob.write_bytes(cross_quad_program(6.5, (("x","ge",4.5),), extra_limit=1.5 if gated else 3.5,
                                                 narrow=narrow, cmpx_gate=gated))
            result=subprocess.run([dump,blob],capture_output=True,text=True)
            assert result.returncode==0,result.stderr
            body=result.stdout[result.stdout.index("define void @main"):]
            branches=[m.start() for m in re.finditer(r"\n  br i1 ",body)]
            phi=body.index(" = phi i32 ")
            quad=[m.start() for m in re.finditer(r"call i32 @dx\.op\.quadOp\.i32",body)]
            vote=body.index("call i1 @dx.op.waveAnyTrue")
            assert len(branches)==2 and len(quad)==3 and branches[0]<phi<min(quad)<max(quad)<vote<branches[1],body
        blob.write_bytes(cross_quad_program(6.5, (("x","ge",4.5),), extra_limit=3.5, incomplete_skip=True))
        result=subprocess.run([dump,blob],capture_output=True,text=True)
        assert result.returncode and "unbound numeric SGPR s12" in result.stderr,result.stderr
        blob.write_bytes(cross_quad_program(6.5, (("x","ge",4.5),), extra_limit=1.5, narrow=True,
                                             cmpx_gate=True, restore_source=22))
        result=subprocess.run([dump,blob],capture_output=True,text=True)
        assert result.returncode and "branch on a wave mask" in result.stderr,result.stderr
        for from_result in (False, True):
            blob.write_bytes(empty_exec_exit(intersect=from_result,from_result=from_result))
            result=subprocess.run([dump,blob],capture_output=True,text=True)
            assert result.returncode==0,result.stderr
            assert "call void @dx.op.discard(i32 82, i1 true)" in result.stdout,result.stdout
        blob.write_bytes(empty_exec_exit(wrong_mask=True))
        result=subprocess.run([dump,blob],capture_output=True,text=True)
        assert result.returncode and "graphics wave or control-flow instruction" in result.stderr,result.stderr
        blob.write_bytes(entry_filter_exit(3.0))
        result=subprocess.run([dump,blob],capture_output=True,text=True)
        assert result.returncode==0,result.stderr
        body=result.stdout[result.stdout.index("define void @main"):]
        vote=body.index("call i1 @dx.op.waveAnyTrue")
        branch=body.index("\n  br i1 ")
        quad=[m.start() for m in re.finditer(r"call i32 @dx\.op\.quadOp\.i32",body)]
        assert len(quad)==4 and vote < quad[0] < quad[1] < branch < quad[2] < quad[3],body
        blob.write_bytes(entry_filter_exit(3.0,clobber=True))
        result=subprocess.run([dump,blob],capture_output=True,text=True)
        assert result.returncode and "graphics wave or control-flow instruction" in result.stderr,result.stderr
        blob.write_bytes(entry_filter_exit(3.0,narrow=False))
        result=subprocess.run([dump,blob],capture_output=True,text=True)
        assert result.returncode==0,result.stderr
        assert "call i1 @dx.op.waveAnyTrue" in result.stdout,result.stdout
        blob.write_bytes(entry_filter_exit(3.0,narrow=False,clobber=True))
        result=subprocess.run([dump,blob],capture_output=True,text=True)
        assert result.returncode and "graphics wave or control-flow instruction" in result.stderr,result.stderr
        blob.write_bytes(entry_filter_exit(3.0,interpolated=True))
        result=subprocess.run([dump,blob],capture_output=True,text=True)
        assert result.returncode==0,result.stderr
        assert "@dx.op.loadInput.f32" in result.stdout,result.stdout
        blob.write_bytes(material_texture_filter())
        result = subprocess.run([dump, blob], capture_output=True, text=True)
        assert result.returncode == 0, result.stderr
        assert "call %dx.types.ResRet.f32 @dx.op.textureLoad.f32" in result.stdout, result.stdout
        assert result.stdout.count(" = phi i32 ") >= 2, result.stdout
        for control in ({"wrong_exec": True}, {"stale_mask": True}):
            blob.write_bytes(material_texture_filter(**control))
            rejected = subprocess.run([dump, blob], capture_output=True, text=True)
            assert rejected.returncode == 1 and ("filtered pixel EXEC" in rejected.stderr or
                                                  "unbound numeric SGPR" in rejected.stderr), rejected.stderr
        blob.write_bytes(selected_texture_filter(3.0))
        result = subprocess.run([dump, blob], capture_output=True, text=True)
        assert result.returncode == 0, result.stderr
        assert "call %dx.types.ResRet.f32 @dx.op.textureLoad.f32" in result.stdout, result.stdout
        assert result.stdout.count(" = phi i32 ") >= 2 and result.stdout.count("call i1 @dx.op.waveAnyTrue") == 3, result.stdout
        blob.write_bytes(selected_texture_filter(3.0, wrong_exec=True))
        rejected = subprocess.run([dump, blob], capture_output=True, text=True)
        assert rejected.returncode == 1 and "filtered pixel EXEC" in rejected.stderr, rejected.stderr
        for shared_restore in (False, True):
            for fast in (False, True):
                blob.write_bytes(filtered_nested_exec(fast=fast, shared_restore=shared_restore))
                result = subprocess.run([dump, blob], capture_output=True, text=True)
                assert result.returncode == 0, result.stderr
                ir = result.stdout
                assert " = phi i32 " in ir and "fcmp olt" in ir, ir
                assert ir.count("call i1 @dx.op.waveAnyTrue") == 3, ir
            blob.write_bytes(filtered_nested_exec(shared_restore=shared_restore, wrong_restore=True))
            rejected = subprocess.run([dump, blob], capture_output=True, text=True)
            assert rejected.returncode == 1 and "filtered pixel EXEC" in rejected.stderr, rejected.stderr
        blob.write_bytes(filtered_interpolation_after_restore())
        result = subprocess.run([dump, blob], capture_output=True, text=True)
        assert result.returncode == 0, result.stderr
        assert "@dx.op.loadInput.f32(i32 4, i32 1, i32 0, i8 2, i32 undef)" in result.stdout, result.stdout
        blob.write_bytes(filtered_interpolation_after_restore(clobber_barycentric=True))
        rejected = subprocess.run([dump, blob], capture_output=True, text=True)
        assert rejected.returncode == 1 and "filtered pixel EXEC" in rejected.stderr, rejected.stderr
        for taken in (False, True):
            blob.write_bytes(scheduled_uniform_vcc(taken=taken))
            result = subprocess.run([dump, blob], capture_output=True, text=True)
            assert result.returncode == 0, result.stderr
            assert "fcmp ole" in result.stdout and "fcmp olt" in result.stdout, result.stdout
        for control in ({"stale_mask": True}, {"stale_vcc": True}):
            blob.write_bytes(scheduled_uniform_vcc(**control))
            rejected = subprocess.run([dump, blob], capture_output=True, text=True)
            assert rejected.returncode == 1 and "filtered pixel EXEC" in rejected.stderr, rejected.stderr
        blob.write_bytes(filtered_linear_exec())
        result = subprocess.run([dump, blob], capture_output=True, text=True)
        assert result.returncode == 0, result.stderr
        assert "select i1" in result.stdout and "phi i32" in result.stdout, result.stdout
        blob.write_bytes(filtered_linear_exec(wrong_restore=True))
        rejected = subprocess.run([dump, blob], capture_output=True, text=True)
        assert rejected.returncode == 1 and "filtered pixel EXEC" in rejected.stderr, rejected.stderr
        blob.write_bytes(filtered_combined_exec())
        result = subprocess.run([dump, blob], capture_output=True, text=True)
        assert result.returncode == 0, result.stderr
        assert "or i32" in result.stdout and "xor i32" in result.stdout, result.stdout
        blob.write_bytes(filtered_combined_exec(clobber_compare=True))
        rejected = subprocess.run([dump, blob], capture_output=True, text=True)
        assert rejected.returncode == 1 and ("unbound numeric SGPR" in rejected.stderr or
                                               "graphics branch on a wave mask" in rejected.stderr), rejected.stderr
        blob.write_bytes(filtered_shared_union())
        result = subprocess.run([dump, blob], capture_output=True, text=True)
        assert result.returncode == 0, result.stderr
        assert result.stdout.count("or i32") >= 2 and "phi i32" in result.stdout, result.stdout
        for invalid in ({"clobber_compare": True}, {"wrong_restore": True}):
            blob.write_bytes(filtered_shared_union(**invalid))
            rejected = subprocess.run([dump, blob], capture_output=True, text=True)
            assert rejected.returncode == 1 and "filtered pixel EXEC" in rejected.stderr, rejected.stderr
        blob.write_bytes(filtered_scheduled_vcc_and())
        result = subprocess.run([dump, blob], capture_output=True, text=True)
        assert result.returncode == 0, result.stderr
        assert "and i32" in result.stdout and "phi i32" in result.stdout, result.stdout
        blob.write_bytes(filtered_scheduled_vcc_and(clobber_vcc=True))
        rejected = subprocess.run([dump, blob], capture_output=True, text=True)
        assert rejected.returncode == 1 and "filtered pixel EXEC" in rejected.stderr, rejected.stderr
        blob.write_bytes(filtered_deferred_vcc_and())
        result = subprocess.run([dump, blob, "--mesh86-quad"], capture_output=True, text=True)
        assert result.returncode == 0, result.stderr
        assert "and i32" in result.stdout and "phi i32" in result.stdout, result.stdout
        assert "waveActiveOp" not in result.stdout and "waveActiveBit" not in result.stdout, result.stdout
        for invalid in ({"bypass": True}, {"clobber": True}):
            blob.write_bytes(filtered_deferred_vcc_and(**invalid))
            rejected = subprocess.run([dump, blob, "--mesh86-quad"], capture_output=True, text=True)
            assert rejected.returncode == 1 and "filtered pixel EXEC" in rejected.stderr, rejected.stderr
        for empty in (False, True):
            blob.write_bytes(filtered_linear_vcc_complement(empty=empty))
            result = subprocess.run([dump, blob], capture_output=True, text=True)
            assert result.returncode == 0, result.stderr
            assert "xor i32" in result.stdout and "select i1" in result.stdout, result.stdout
        for invalid in ({"wrong_restore": True}, {"wrong_invert": True}):
            blob.write_bytes(filtered_linear_vcc_complement(**invalid))
            rejected = subprocess.run([dump, blob], capture_output=True, text=True)
            assert rejected.returncode == 1 and "filtered pixel EXEC" in rejected.stderr, rejected.stderr
        blob.write_bytes(filtered_typed_buffer_prefix())
        result = subprocess.run([dump, blob], capture_output=True, text=True)
        assert result.returncode == 0, result.stderr
        assert "call %dx.types.ResRet.i32 @dx.op.bufferLoad.i32" in result.stdout, result.stdout
        blob.write_bytes(filtered_typed_buffer_prefix(clobber_descriptor=True))
        rejected = subprocess.run([dump, blob], capture_output=True, text=True)
        assert rejected.returncode == 1 and "filtered pixel EXEC" in rejected.stderr, rejected.stderr
        blob.write_bytes(filtered_typed_buffer_prefix(read_xy=True))
        result = subprocess.run([dump, blob], capture_output=True, text=True)
        assert result.returncode == 0, result.stderr
        assert result.stdout.count("call %dx.types.ResRet.i32 @dx.op.bufferLoad.i32") == 2, result.stdout
        assert re.search(r"extractvalue %dx\.types\.ResRet\.i32 %[^,]+, 1", result.stdout), result.stdout
        blob.write_bytes(filtered_typed_buffer_prefix(read_xy=True, clobber_xy_descriptor=True))
        rejected = subprocess.run([dump, blob], capture_output=True, text=True)
        assert rejected.returncode == 1 and "filtered pixel EXEC" in rejected.stderr, rejected.stderr
        blob.write_bytes(filtered_wave32_comparison())
        result = subprocess.run([dump, blob, "--mesh86-quad"], capture_output=True, text=True)
        assert result.returncode == 0, result.stderr
        for kind in (2, 3):
            assert re.search(rf"call i32 @dx\.op\.waveActiveOp\.i32\(i32 119, i32 %\w+, i8 {kind}, i8 1\)",
                             result.stdout), result.stdout
        bit_or = re.search(r"call i32 @dx\.op\.waveActiveBit\.i32\(i32 120, i32 (%\w+), i8 1\)",
                           result.stdout)
        assert bit_or and "waveReadLaneFirst" not in result.stdout, result.stdout
        selected = re.search(rf"{bit_or[1]} = select i1 %\w+, i32 (%\w+), i32 0", result.stdout)
        assert selected, result.stdout
        assert re.search(rf"{selected[1]} = phi i32 [^\n]*\[ 0, %g\d+ \]", result.stdout), result.stdout
        rejected = subprocess.run([dump, blob, "--mesh86"], capture_output=True, text=True)
        assert rejected.returncode == 1 and "filtered pixel EXEC" in rejected.stderr, rejected.stderr
        for invalid in ({"wrong_tree": True}, {"wrong_neutral": True}):
            blob.write_bytes(filtered_wave32_comparison(**invalid))
            rejected = subprocess.run([dump, blob, "--mesh86-quad"], capture_output=True, text=True)
            assert rejected.returncode == 1 and "filtered pixel EXEC" in rejected.stderr, rejected.stderr
        for logical in (False, True):
            blob.write_bytes(filtered_wave32_parking(logical_mask=logical))
            result = subprocess.run([dump, blob, "--mesh86-quad"], capture_output=True, text=True)
            assert result.returncode == 0 and "waveReadLaneAt" not in result.stdout, result.stderr
            if not logical:
                assert re.search(r"phi i32 [^\n]*\[ 1082130432, %g\d+ \]", result.stdout), result.stdout
        blob.write_bytes(filtered_wave32_parking(packed_high=True))
        result = subprocess.run([dump, blob, "--mesh86-quad"], capture_output=True, text=True)
        assert result.returncode == 0 and "waveReadLaneAt" not in result.stdout, result.stderr
        for invalid in ({"missing_save": True}, {"vector_observer": True}):
            blob.write_bytes(filtered_wave32_parking(**invalid))
            rejected = subprocess.run([dump, blob, "--mesh86-quad"], capture_output=True, text=True)
            assert rejected.returncode == 1 and "filtered pixel EXEC" in rejected.stderr, rejected.stderr
        blob.write_bytes(filtered_wave32_parking(logical_mask=True, use_mask=True))
        rejected = subprocess.run([dump, blob, "--mesh86-quad"], capture_output=True, text=True)
        assert rejected.returncode == 1 and "restored pixel EXEC mask" in rejected.stderr, rejected.stderr
        for width in (7, 32):
            blob.write_bytes(filtered_wave32_bitfield(width))
            result = subprocess.run([dump, blob, "--mesh86-quad"], capture_output=True, text=True)
            assert result.returncode == 0, result.stderr
            assert result.stdout.count("call i32 @dx.op.waveReadLaneFirst.i32") == 2, result.stdout
            assert re.search(r"icmp ne i32 %\w+, 32", result.stdout), result.stdout
            assert re.search(r"select i1 %\w+, i32 %\w+, i32 4294967295", result.stdout), result.stdout
        rejected = subprocess.run([dump, blob, "--mesh86"], capture_output=True, text=True)
        assert rejected.returncode == 1 and "filtered pixel EXEC" in rejected.stderr, rejected.stderr
        for invalid in ({"wrong_compare": True}, {"wrong_pick": True}):
            blob.write_bytes(filtered_wave32_bitfield(32, **invalid))
            rejected = subprocess.run([dump, blob, "--mesh86-quad"], capture_output=True, text=True)
            assert rejected.returncode == 1 and "filtered pixel EXEC" in rejected.stderr, rejected.stderr
        blob.write_bytes(filtered_local_readfirstlane())
        result = subprocess.run([dump, blob], capture_output=True, text=True)
        assert result.returncode == 0, result.stderr
        assert "fdiv float" in result.stdout and "waveReadLaneFirst" not in result.stdout, result.stdout
        for invalid in ({"varying": True}, {"clobber": True}):
            blob.write_bytes(filtered_local_readfirstlane(**invalid))
            rejected = subprocess.run([dump, blob], capture_output=True, text=True)
            assert rejected.returncode == 1 and "wave-uniform reaching value" in rejected.stderr, rejected.stderr
        for case in ("zero", "nonzero"):
            blob.write_bytes(selected_texture_filter(3.0, vcc_case=case))
            result = subprocess.run([dump, blob], capture_output=True, text=True)
            assert result.returncode == 0, result.stderr
            assert "fcmp oeq" in result.stdout and result.stdout.count("call i1 @dx.op.waveAnyTrue") == 3, result.stdout
            blob.write_bytes(selected_texture_filter(3.0, implicit=True, vcc_case=case))
            result = subprocess.run([dump, blob], capture_output=True, text=True)
            assert result.returncode == 0, result.stderr
            assert "call %dx.types.ResRet.f32 @dx.op.sample.f32" in result.stdout, result.stdout
            for scc in (False, True):
                blob.write_bytes(selected_texture_filter(3.0, implicit_in_arm=True, vcc_case=case, scc_in_arm=scc))
                result = subprocess.run([dump, blob], capture_output=True, text=True)
                assert result.returncode == 0, result.stderr
                assert "call %dx.types.ResRet.f32 @dx.op.sample.f32" in result.stdout, result.stdout
        blob.write_bytes(selected_texture_filter(3.0, implicit_in_arm=True, vcc_case="nonzero",
                                                scc_in_arm=True, foreign_arm_entry=True))
        rejected = subprocess.run([dump, blob], capture_output=True, text=True)
        assert rejected.returncode == 1 and "filtered pixel EXEC" in rejected.stderr, rejected.stderr
        for case in ("varying", "wrong_mask"):
            for in_arm in (False, True):
                blob.write_bytes(selected_texture_filter(3.0, vcc_case=case, implicit_in_arm=in_arm))
                rejected = subprocess.run([dump, blob], capture_output=True, text=True)
                assert rejected.returncode == 1 and "filtered pixel EXEC" in rejected.stderr, rejected.stderr
        for case in ("exec_select", "exec_select_false"):
            blob.write_bytes(selected_texture_filter(3.0, vcc_case=case))
            result = subprocess.run([dump, blob], capture_output=True, text=True)
            assert result.returncode == 0, result.stderr
            assert "icmp eq i32" in result.stdout and ", 65535" in result.stdout, result.stdout
        blob.write_bytes(selected_texture_filter(3.0, vcc_case="exec_select_clobber"))
        rejected = subprocess.run([dump, blob], capture_output=True, text=True)
        assert rejected.returncode == 1 and "filtered pixel EXEC" in rejected.stderr, rejected.stderr
        for first, second in ((False, False), (False, True), (True, False), (True, True)):
            blob.write_bytes(selected_texture_filter(3.0, conjunction=(first, second)))
            result = subprocess.run([dump, blob], capture_output=True, text=True)
            assert result.returncode == 0, result.stderr
            assert result.stdout.count("fcmp oeq") >= 2, result.stdout
        blob.write_bytes(selected_texture_filter(3.0, vcc_case="varying", conjunction=(True, True)))
        rejected = subprocess.run([dump, blob], capture_output=True, text=True)
        assert rejected.returncode == 1 and "filtered pixel EXEC" in rejected.stderr, rejected.stderr
        for lt, ge in ((False, False), (False, True), (True, False), (True, True)):
            blob.write_bytes(selected_texture_filter(3.0, cndmask_terms=(lt, ge)))
            result = subprocess.run([dump, blob], capture_output=True, text=True)
            assert result.returncode == 0, result.stderr
            assert "fcmp olt" in result.stdout and "fcmp oge" in result.stdout, result.stdout
        blob.write_bytes(selected_texture_filter(3.0, cndmask_terms=(True, True), clobber_compare=True))
        rejected = subprocess.run([dump, blob], capture_output=True, text=True)
        assert rejected.returncode == 1 and "requires a reaching graphics comparison" in rejected.stderr, rejected.stderr
        blob.write_bytes(filtered_active_readfirstlane())
        result = subprocess.run([dump, blob], capture_output=True, text=True)
        assert result.returncode == 0, result.stderr
        for invalid in ({"varying": True}, {"clobber": True}):
            blob.write_bytes(filtered_active_readfirstlane(**invalid))
            rejected = subprocess.run([dump, blob], capture_output=True, text=True)
            assert rejected.returncode == 1 and "wave-uniform reaching value" in rejected.stderr, rejected.stderr
        blob.write_bytes(filtered_comparison_sample())
        result = subprocess.run([dump, blob], capture_output=True, text=True)
        assert result.returncode == 0, result.stderr
        assert "call %dx.types.ResRet.f32 @dx.op.sampleCmpLevelZero.f32" in result.stdout, result.stdout
        blob.write_bytes(filtered_comparison_sample(implicit=True))
        rejected = subprocess.run([dump, blob], capture_output=True, text=True)
        assert rejected.returncode == 1 and "filtered pixel EXEC" in rejected.stderr, rejected.stderr
        for in_arm in (False, True):
            blob.write_bytes(selected_texture_filter(3.0, quad_swizzle=False, swizzle_in_arm=in_arm))
            result = subprocess.run([dump, blob], capture_output=True, text=True)
            assert result.returncode == 0, result.stderr
            assert "call i32 @dx.op.quadReadLaneAt.i32" in result.stdout, result.stdout
        blob.write_bytes(selected_texture_filter(3.0, quad_swizzle=True, bitmode_swizzle=True))
        rejected = subprocess.run([dump, blob], capture_output=True, text=True)
        assert rejected.returncode == 1 and "filtered pixel EXEC" in rejected.stderr, rejected.stderr
        for second in (False,True):
            blob.write_bytes(shared_exec_filter(second=second))
            result=subprocess.run([dump,blob],capture_output=True,text=True)
            assert result.returncode==0,result.stderr
            assert result.stdout.count(" = phi i32 ") >= 2 and result.stdout.count("call i1 @dx.op.waveAnyTrue") == 1
        blob.write_bytes(shared_exec_filter(wrong_save=True))
        rejected=subprocess.run([dump,blob],capture_output=True,text=True)
        assert rejected.returncode and "filtered pixel EXEC" in rejected.stderr,rejected.stderr
        for limit in (0.0,4.0,9.0):
            blob.write_bytes(shared_exec_filter(complement_limit=limit))
            result=subprocess.run([dump,blob],capture_output=True,text=True)
            assert result.returncode==0,result.stderr
            assert result.stdout.count("call i1 @dx.op.waveAnyTrue") == 2, result.stdout
        blob.write_bytes(shared_exec_filter(complement_limit=4.0,wrong_complement=True))
        rejected=subprocess.run([dump,blob],capture_output=True,text=True)
        assert rejected.returncode and "filtered pixel EXEC" in rejected.stderr,rejected.stderr
        for neg, move in ((False, False), (True, False), (False, True)):
            blob.write_bytes(shared_exec_filter(complement_limit=4.0,scalar_read=neg,move_read=move))
            result=subprocess.run([dump,blob],capture_output=True,text=True)
            assert result.returncode==0,result.stderr
            assert "fcmp olt" in result.stdout and "waveReadLane" not in result.stdout,result.stdout
        for options,reason in (({"varying_read":True},"readfirstlane requires a wave-uniform"),
                               ({"clobber_scalar_mask":True},"filtered pixel EXEC")):
            blob.write_bytes(shared_exec_filter(complement_limit=4.0,scalar_read=False,**options))
            rejected=subprocess.run([dump,blob],capture_output=True,text=True)
            assert rejected.returncode and reason in rejected.stderr,rejected.stderr
        blob.write_bytes(shared_exec_filter(complement_limit=4.0, exact_tail=True))
        result = subprocess.run([dump, blob], capture_output=True, text=True)
        assert result.returncode == 0, result.stderr
        assert "call void @dx.op.discard" in result.stdout and " = phi i32 " in result.stdout, result.stdout
        for invalid in ("restore", "implicit", "scalar_escape", "compare_clobber"):
            blob.write_bytes(shared_exec_filter(complement_limit=4.0, exact_tail=True, bad_exact=invalid))
            rejected = subprocess.run([dump, blob], capture_output=True, text=True)
            assert rejected.returncode == 1, rejected.stderr


def main(cli, raster, sdk, backend="hardware"):
    with TemporaryDirectory() as tmp:
        work=Path(tmp)
        source, vs, ps = work/"source", work/"vs.cso", work/"ps.cso"
        def vertex(kind):
            source.write_text(VERTEX[kind])
            subprocess.run([Path(sdk)/"dxc.exe","-T","vs_6_6","-Fo",vs,source],check=True)
        vertex("full")
        def compile_guest(blob, profile="gfx1013-container-ps"):
            source.write_bytes(blob)
            return subprocess.run([cli,sdk,work/"cache",profile,source,ps],
                                  capture_output=True,text=True)
        def run(blob, pixels, texels=None, profile="gfx1013-container-ps"):
            result=compile_guest(blob, profile)
            assert not result.returncode,result.stderr
            expected=work/"expected.bin"
            expected.write_bytes(b"".join(struct.pack("<4f",*pixel) for pixel in pixels))
            args = [raster, backend, "--startup-pixel-words", vs, ps, "8", "2", expected]
            if texels is not None:
                texture = work / "texels.bin"
                texture.write_bytes(struct.pack("<16f", *texels))
                args.append(texture)
            result=subprocess.run(args,capture_output=True,text=True)
            if result.returncode==77: sys.exit(77)
            return result
        def draw(blob, pixels, texels=None, profile="gfx1013-container-ps"):
            result=run(blob,pixels,texels,profile)
            assert result.returncode==0,(result.stdout,result.stderr)
            print(result.stdout.strip())
        # On a 2x2 quad, compare the vertical neighbor with the negated
        # current value. The equal case on column two checks ordered GT.
        cmp_code=[sop1(10,126,126),0x06220300,0x062222ff,0xc0600000, # v17 = x+y-3.5
                  0x7c0822fa,0xff4c4e11,0x7e0402f2,0x02000480]
        def quad_compare(code):
            return patched_pixel(len(code),code,input_address=0x300,
                                 input_signature=((b"ISG1",signature(b"SV_Position",1)),))
        expected=[(float(x>=3),)*4 for y in range(2) for x in range(8)]
        draw(quad_compare(cmp_code),expected)
        # The high word of v54 contains floor(x). Its low word is zero.
        # -1 as 32-bit raw bits is qNaN (class bit 1), while 0x7c01 is
        # binary16 sNaN (bit 0). Both arms write v0, on complementary EXEC.
        for half in (False,True):
            selector=[0x7d1e6cf9,0x0586b40f] if half else [0x7d106cf9,0x0586b4c1]
            seq=[0x7e6c0f00,0x346c6c90,0xbe8f03ff,0x7c01,0xbebc047e,
                 *selector,0xbeb40834,0x87fe7e34,0xbf880001,0x7e0002f2,
                 0x8afe7e3c,0x7e0002f0,0xbefe043c]
            flags=1 if half else 2
            reference=[(0.5 if x & flags else 1.0,)*4 for y in range(2) for x in range(8)]
            draw(quad_compare(seq),reference)
        for control in (0xff4ce411,0xff0c4e11): # Identity permutation or unnegated src1.
            wrong=cmp_code.copy()
            wrong[5]=control
            failed=run(quad_compare(wrong),expected)
            assert failed.returncode==1 and "pixels differ" in failed.stderr,failed.stderr
        check_packed_and_exact_exec(draw, compile_guest)
        for lo,hi,narrow in ((0,0,False),(0,1,False),(0x80000000,0,False),
                             (0x80000021,0x42,False),(0,1,True),(0x22,0,True)):
            a,b=quad_mask(lo),0 if narrow else quad_mask(hi)
            pixel=(a&255,b&255,2 if a or b else 1,a>>24)
            draw(packed(lo,hi,narrow),[pixel]*16)
            print(f"wave{32 if narrow else 64} {hi:08x}:{lo:08x} -> {pixel}")
        for limit in (0,0.5,2.5,9):
            values=[(float((x^1)+0.5) if x+0.5<=limit else -1.0,)*4 for y in range(2) for x in range(8)]
            draw(raster_program(limit),values)
            print(f"filtered coverage limit={limit}: {sum(x[0]!=-1.0 for x in values)}/16 pixels survived")
        for lower in (1.5,4.5):
            values=[(float((x^1)+0.5) if lower<=x+0.5<=2.5 else -1.0,)*4 for y in range(2) for x in range(8)]
            draw(raster_program(2.5,lower=lower),values)
            print(f"two coverage filters [{lower},2.5]: {sum(x[0]!=-1.0 for x in values)}/16 pixels survived")
        rejected=compile_guest(raster_program(2.5,cross=True))
        assert rejected.returncode and "complete guest vote or a quad-local continuation" in rejected.stderr,rejected.stderr
        # Cross-quad EXECZ: the CPU reference comes from the measured desktop quads and waves of each draw.
        controls, cross_controls, measured = {}, 0, {}
        for kind,limit,terms,base in CASES:
            vertex(kind)
            if kind not in measured:
                measured[kind]=desktop_quads(work,raster,sdk,backend,vs)
                quads,width=measured[kind]
                waves={w for w,_ in quads}
                print(f"{kind} draw: {width} lanes, {len(quads)} quads in {len(waves)} waves, "
                      f"{sum(1 for w in waves if sum(1 for q,_ in quads if q==w)>1)} waves with more than one quad, "
                      f"{sum(h for _,lanes in quads for _,h in lanes)} helper lanes")
            quads,_=measured[kind]
            blob=cross_quad_program(limit,terms,base=base)
            reference=lambda vote: cross_quad_reference(limit,terms,quads,vote,base=base)
            whole=reference("wave")
            draw(blob,whole)
            label=f"{kind} limit={limit} {base} {terms}"
            print(f"cross-quad {label}: {sum(p[0]!=-1.0 for p in whole)}/16 survive, "
                  f"s14 {sorted({p[2] for p in whole if p[0]!=-1.0})}")
            for vote in ("quad","plain","survivors"):
                other=reference(vote)
                if other==whole:
                    continue
                result=run(blob,other)
                assert result.returncode==1 and "pixels differ" in result.stderr,(vote,label,result.stderr)
                print(f"  {vote} vote reference: {next(l for l in result.stderr.splitlines() if 'pixels differ' in l)}")
                controls[vote]=controls.get(vote,0)+1
                cross_controls+=vote=="quad"
        assert cross_quad_reference(6.5,(("x","le",-1.0),),measured["full"][0],"wave")== \
               cross_quad_reference(6.5,(("x","le",-1.0),),measured["full"][0],"quad")
        assert controls.get("plain",0)>=3,controls  # the three single-helper masks are decided by the quad OR
        vertex("full")
        for keep in (False, True):
            draw(empty_exec_exit(keep=keep,intersect=True,from_result=True),
                 [(1.0 if keep else -1.0,) * 4] * 16)
        for limit in (0.0,3.0,9.0):
            draw(entry_filter_exit(limit),[(2.0 if lane % 8 + 0.5 <= limit else -1.0,) * 4 for lane in range(16)])
            draw(entry_filter_exit(limit,narrow=False),[(2.0 if lane % 8 + 0.5 <= limit else -1.0,) * 4 for lane in range(16)])
        texels = (2,2,0,2,2,0,2,0, 2,0,0,2,2,2,0,0)
        for take, gate, texture_data in ((False, True, texels), (True, True, texels), (True, False, (2,) * 16)):
            values = []
            for lane, value in enumerate(texture_data):
                x = lane % 8
                killed = take and value > 1 and (not gate or x >= 1)
                values.append((-1.0 if x == 7 or killed else 2.0 + (value if take else 0.0),) * 4)
            draw(material_texture_filter(take=take, x_gate=gate), values, texture_data)
            print(f"material Texture2D filter take={take}, x_gate={gate}: {sum(p[0] != -1.0 for p in values)}/16 survived")
        for take, scalar_kill, threshold in ((False, True, -1.0), (True, True, 9.0),
                                            (True, False, 3.0), (True, True, 3.0), (True, True, -1.0)):
            values = []
            for lane, value in enumerate(texels):
                x = lane % 8 + 0.5
                killed = take and x > threshold and (scalar_kill or value > 1)
                values.append((-1.0 if x > 6.5 or killed else 2.0,) * 4)
            draw(selected_texture_filter(threshold, take=take, scalar_kill=scalar_kill), values, texels)
            print(f"selected Texture2D filter take={take}, scalar={scalar_kill}, threshold={threshold}: "
                  f"{sum(p[0] != -1.0 for p in values)}/16 survived")
        nested_texels = (0, 0, 0, 0, 0, 0, 2, 0, 0, 0, 2, 0, 0, 2, 0, 0)
        for shared_restore in (False, True):
            for fast in (False, True):
                values = []
                for lane, texel in enumerate(nested_texels):
                    x, y = position(lane)
                    color = 2.0
                    if x > 2.0:
                        if fast:
                            color = 0.5
                        elif not shared_restore or x > 5.0 or y > 1.0:
                            color = 4.0 if x > 4.0 else 1.0
                    if x > 6.5 or (x > 3.0 and texel > 1.0):
                        color = -1.0
                    values.append((color,) * 4)
                draw(filtered_nested_exec(fast=fast, shared_restore=shared_restore), values, nested_texels)
            rejected = compile_guest(filtered_nested_exec(shared_restore=shared_restore, wrong_restore=True))
            assert rejected.returncode == 1 and "filtered pixel EXEC" in rejected.stderr, rejected.stderr
        rejected = compile_guest(filtered_interpolation_after_restore(clobber_barycentric=True))
        assert rejected.returncode == 1 and "filtered pixel EXEC" in rejected.stderr, rejected.stderr
        source.write_text("struct Out { float4 pos:SV_Position; float4 tc:TEXCOORD; };"
                          "Out main(uint i:SV_VertexID) { Out o;"
                          "o.pos=float4(i==1?3:-1,i==2?3:-1,0,1);"
                          "o.tc=float4(5,6,7,8); return o; }")
        subprocess.run([Path(sdk)/"dxc.exe", "-T", "vs_6_6", "-Fo", vs, source], check=True)
        values = []
        for lane, texel in enumerate(nested_texels):
            x, _ = position(lane)
            discarded = x > 6.5 or (x > 3.0 and texel > 1.0)
            values.append((-1.0 if discarded else 7.0 + (4.0 if x > 4.0 else 0.0),) * 4)
        draw(filtered_interpolation_after_restore(), values, nested_texels)
        root = work / "root.hlsl"
        root.write_text('#define RS "RootFlags(CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED), '
                        'RootConstants(num32BitConstants=1, b0), DescriptorTable(SRV(t0))"\n')
        subprocess.run([Path(sdk)/"dxc.exe", "-T", "rootsig_1_1", "-E", "RS", root,
                        "-Fo", source.with_suffix(".root")], check=True)
        profile = "gfx1013-mesh86-ps-quad"
        rejected = compile_guest(selected_texture_filter(3.0, packed=True, clobber_barycentric=True), profile)
        assert rejected.returncode == 1 and ("FP16" in rejected.stderr or "barycentric" in rejected.stderr), rejected.stderr
        source.write_text("struct Out { float4 pos:SV_Position; float3 tc:TEXCOORD; float4 color:COLOR; };"
                          "Out main(uint i:SV_VertexID) { Out o;"
                          "o.pos=float4(i==1?3:-1,i==2?3:-1,0,1);"
                          "o.tc=float3(5,6,7); o.color=float4(1.25,2,3,4); return o; }")
        subprocess.run([Path(sdk)/"dxc.exe", "-T", "vs_6_6", "-Fo", vs, source], check=True)
        values = []
        for lane, value in enumerate(texels):
            x, _ = position(lane)
            values.append((-1.0 if x > 6.5 or (x > 3.0 and value > 1) else 1.25,) * 4)
        draw(selected_texture_filter(3.0, packed=True), values, texels, profile)
        print("packed FP16 interpolation after the selected Texture2D filter matched all 16 pixels")
        vertex("full")
        for center in (2.0, 0.5):
            texture_data = list(texels)
            texture_data[12] = center
            values = []
            for lane, value in enumerate(texture_data):
                x, _ = position(lane)
                values.append((-1.0 if x > 6.5 or (x > 3.0 and value > 1) else center,) * 4)
            draw(selected_texture_filter(3.0, implicit=True), values, texture_data)
        print("implicit Texture2D sample after the material join matched both textures")
        for case, color in (("zero", 4.0), ("nonzero", 2.0)):
            values = []
            for lane, value in enumerate(texels):
                x, _ = position(lane)
                values.append((-1.0 if x > 6.5 or (x > 3.0 and value > 1) else color,) * 4)
            draw(selected_texture_filter(3.0, vcc_case=case), values, texels)
        print("scalar-derived VCC branch matched both colors without changing coverage")
        for taken in (False, True):
            values = []
            for lane, texel in enumerate(texels):
                x, _ = position(lane)
                color = float(x > 4) + (0.0 if taken else 2.0)
                values.append((-1.0 if x > 6.5 or (x > 3.0 and texel > 1) else color,) * 4)
            draw(scheduled_uniform_vcc(taken=taken), values, texels)
        linear_texels = (0,) * 16
        values = []
        for lane in range(16):
            x, _ = position(lane)
            color = -1.0 if x > 6.5 else 4.0 if x > 5 else 1.0 if x > 4 else 2.0
            values.append((color,) * 4)
        draw(filtered_linear_exec(), values, linear_texels)
        values = []
        for lane in range(16):
            x, y = position(lane)
            color = -1.0 if x > 6.5 else 4.0 if x <= 5 and y <= 1 else 2.0
            values.append((color,) * 4)
        draw(filtered_combined_exec(), values, linear_texels)
        values = []
        for lane in range(16):
            x, y = position(lane)
            selected = x > 1.0 and (x < 3.0 or x > 5.0 or y > 1.0)
            values.append((-1.0 if x > 6.5 else 4.0 if selected else 2.0,) * 4)
        draw(filtered_shared_union(), values, linear_texels)
        values = []
        for lane in range(16):
            x, y = position(lane)
            values.append((-1.0 if x > 6.5 else 4.0 if x > 4.0 and y > 1.0 else 2.0,) * 4)
        draw(filtered_scheduled_vcc_and(), values, linear_texels)
        draw(filtered_local_readfirstlane(), [(-1.0 if x > 6.5 else 1.0 if x > 2.0 else 2.0,) * 4
                                               for x, _ in map(position, range(16))], linear_texels)
        for empty in (False, True):
            values = []
            for lane in range(16):
                x, y = position(lane)
                color = -1.0 if x > 6.5 else 2.0 if x <= 1.0 else 5.0 if not empty and x > 3.0 and y > 1.0 else 3.0
                values.append((color,) * 4)
            draw(filtered_linear_vcc_complement(empty=empty), values, linear_texels)
        texture_data = list(texels)
        texture_data[12], texture_data[13] = 0.25, 0.75
        for case, color in (("zero", 0.25), ("nonzero", 0.75)):
            values = []
            for lane, value in enumerate(texture_data):
                x, _ = position(lane)
                values.append((-1.0 if x > 6.5 or (x > 3.0 and value > 1) else color,) * 4)
            draw(selected_texture_filter(3.0, implicit=True, vcc_case=case), values, texture_data)
        print("implicit Texture2D after the scalar branch selected both UV values with unchanged coverage")
        for scc in (False, True):
            for case, color in (("zero", 4.0), ("nonzero", 0.75)):
                values = []
                for lane, value in enumerate(texture_data):
                    x, _ = position(lane)
                    values.append((-1.0 if x > 6.5 or (x > 3.0 and value > 1) else color,) * 4)
                draw(selected_texture_filter(3.0, implicit_in_arm=True, vcc_case=case, scc_in_arm=scc), values, texture_data)
        print("implicit Texture2D inside VCC and SCC uniform branches matched the sampled and bypass colors")
        for first, second in ((False, False), (False, True), (True, False), (True, True)):
            color = 4.0 if first and second else 2.0
            values = []
            for lane, value in enumerate(texels):
                x, _ = position(lane)
                values.append((-1.0 if x > 6.5 or (x > 3.0 and value > 1) else color,) * 4)
            draw(selected_texture_filter(3.0, conjunction=(first, second)), values, texels)
        print("two scalar VCC comparisons matched the conjunction truth table without changing coverage")
        for exec_on_true, color in ((False, 2.0), (True, 4.0)):
            draw(loop_exec_select(exec_on_true), [(color,) * 4] * 16)
        rejected = compile_guest(loop_exec_select(True, clobber_high=True))
        assert rejected.returncode and ("compare mask half overwritten" in rejected.stderr or
                                        "unproven graphics CNDMASK source" in rejected.stderr), rejected.stderr
        print("wave64 loop EXEC selection matched both operand orders and rejected a clobbered mask half")
        for lt, ge in ((False, False), (False, True), (True, False), (True, True)):
            color = (4.0 if lt else 2.0) + (0.0 if ge else 1.0)
            values = []
            for lane, value in enumerate(texels):
                x, _ = position(lane)
                values.append((-1.0 if x > 6.5 or (x > 3.0 and value > 1) else color,) * 4)
            draw(selected_texture_filter(3.0, cndmask_terms=(lt, ge)), values, texels)
        print("filtered CNDMASK and scalar VCC branch matched all four combinations without changing coverage")
        values = [(-1.0 if position(lane)[0] > 6.5 or (position(lane)[0] > 3.0 and value > 1) else 6.0,) * 4
                  for lane, value in enumerate(texels)]
        draw(filtered_active_readfirstlane(), values, texels)
        print("filtered first-active-lane arithmetic matched readback with varying old register values")
        for taken in (False, True):
            values = []
            for lane, value in enumerate(texels):
                x, _ = position(lane)
                neighbor = float((lane % 8) & ~1) + 1.5 + (0.0 if taken else 1.0)
                values.append((-1.0 if x > 6.5 or (x > 3.0 and value > 1) else neighbor,) * 4)
            draw(selected_texture_filter(3.0, quad_swizzle=taken), values, texels)
            arm_values = [tuple(2.0 if taken and c >= 0.0 else c for c in pixel) for pixel in values]
            draw(selected_texture_filter(3.0, quad_swizzle=taken, swizzle_in_arm=True), arm_values, texels)
        print("fixed quad swizzle after the scalar bypass matched both paths and uncovered neighbors")
        for second in (False,True):
            values = []
            for lane in range(16):
                x,_ = position(lane)
                selected = x <= 3 if second else x > 3
                color = (4.0 if x <= 4 else 0.0) if selected else (1.0 if second else 2.0)
                values.append((-1.0 if x > 6.5 else color,) * 4)
            draw(shared_exec_filter(second=second), values)
        print("two wave64 EXECZ gates shared one lane-local arm and preserved each skip value")
        for limit in (0.0,4.0,9.0):
            values = []
            for lane in range(16):
                x, _ = position(lane)
                color = 2.0 if x <= 3 else (4.0 if x <= 4 else 0.0)
                values.append((-1.0 if x > 6.5 or x >= limit else color,) * 4)
            draw(shared_exec_filter(complement_limit=limit), values)
        print("wave64 complement filter matched empty, partial and unchanged coverage")
        for neg, move in ((False, False), (True, False), (False, True)):
            values = [((0.0 if neg else 4.0) if position(lane)[0] < 4 else -1.0,) * 4 for lane in range(16)]
            draw(shared_exec_filter(complement_limit=4.0,scalar_read=neg,move_read=move), values)
        print("reused wave64 scalar VCC plus uniform readfirstlane matched both branch outcomes")
        values = []
        for lane in range(16):
            x, _ = position(lane)
            values.append(((1.0 if x < 2 else (2.0 if x <= 3 else 4.0)) if x < 4 else -1.0,) * 4)
        draw(shared_exec_filter(complement_limit=4.0, exact_tail=True), values)
        print("exact wave64 coverage and class-filtered arm matched surviving pixels and colors")
        terms=(("x","ge",4.5),)
        quads,_=measured["full"]
        for take,limit in ((False,6.5),(True,3.5)):
            blob=cross_quad_program(6.5,terms,extra_limit=3.5,take_filter=take,narrow=True)
            draw(blob,cross_quad_reference(limit,terms,quads,"wave"))
        blob=cross_quad_program(6.5,terms,extra_limit=1.5,narrow=True,cmpx_gate=True)
        draw(blob,cross_quad_reference(3.5,terms,quads,"wave"))
        # Lane reads, vector writes, branches and EXEC changes inside the region keep a named refusal.
        for label,region,reason in (
                ("DPP inside the region",(0x7e0402fa,0xff04b100),"may only write scalars"),
                ("VGPR write inside the region",(vmove(1,14),),"may only write scalars"),
                ("EXEC read inside the region",(sop1(4,20,126),),"may only write scalars"),
                ("branch inside the region",(0xbf820000,),"region contains a branch"),
                ("EXEC rewritten inside the region",(sop1(4,126,16),),"must branch to the exact coverage restore"),
                ("s_setreg_b32 inside the region",(0xb98e0801,),"hardware register"),
                ("s_getreg_b32 inside the region",(0xb9140801,),"hardware register")):
            rejected=compile_guest(cross_quad_program(6.5,(("x","le",1.0),),region=region))
            assert rejected.returncode and reason in rejected.stderr,(label,rejected.stderr)
            print(f"refused: {label}: ok")
        # The pixel program now consumes an interpolated value produced by
        # the VS, including a negative coordinate from a WQM helper.
        source.write_text("struct Out { float4 tc:TEXCOORD; float4 pos:SV_Position; };"
                          "Out main(uint i:SV_VertexID) { Out o;"
                          "o.pos=float4(i==1?3:-1,i==2?3:-1,0,1);"
                          "o.tc=float4(0,0,3.25-(o.pos.x+1)*4,0); return o; }")
        subprocess.run([Path(sdk)/"dxc.exe","-T","vs_6_6","-Fo",vs,source],check=True)
        values=[(16+3.25-((x^1)+0.5) if x+0.5<=3.25 else -1.0,)*4 for y in range(2) for x in range(8)]
        draw(raster_program(),values)
        print("attr3.z perspective interpolation, VCC filter and WQM/EXECZ: all 16 pixels matched")
        print(f"cross-quad EXECZ negative controls that differ from the readback: {controls}")
        if not cross_controls:
            reason=f"no desktop wave holds two quads ({measured['full'][1]} lanes)"
            if backend=="hardware":
                # Every other check passed; the cross-quad decision itself was not exercised.
                print(f"skip: the cross-quad quad-local control needs two quads in one wave: {reason}")
                sys.exit(77)
            print(f"SKIPPED cross-quad quad-local control: {reason}")


if __name__=="__main__":
    if sys.argv[1]=="ir":
        ir_main(sys.argv[2])
    else:
        main(*sys.argv[1:])
