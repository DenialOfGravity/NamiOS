// (GPU-55 G3.7) Adreno 620 hardware tessellation (AIR -> NIR -> ir3 HS/DS, PM4 encoding, C API round-trip).
//
// SPDX-License-Identifier: MIT
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "hakios-metal/a6xx.hpp"
#include "hakios-metal/a6xx_render_helpers.hpp"
#include "hakios-metal/a6xx_render_regs.hpp"
#include "hakios-metal/command.hpp"
#include "hakios-metal/compiler.hpp"
#include "hakios-metal/fake_gpu.hpp"
#include "hakios-metal/hakios_metal.h"
#include "hakios-metal/metallib.hpp"
#include "hakios-metal/pm4.hpp"
#include "hakios-metal/render.hpp"
#include "hakios-metal/texture.hpp"
#include "fixtures/end_only.hpp"
#include "fixtures/tri_flat_fs_air.hpp"
#include "fixtures/tri_flat_vs_air.hpp"
#include "test.hpp"

using namespace hakios::metal;
namespace kernels = hakios::metal::kernels;

namespace {

constexpr uint32_t regid(uint32_t n, uint32_t c) { return n * 4 + c; }
constexpr uint8_t kSlotPos = 0, kSlotBaryPerspPixel = 56, kFragData0 = 4;

Stage makeEmptyStage(uint8_t kind, const Kernel& k) {
    Stage s{};
    s.k = k;
    s.kind = kind;
    s.vertexIdRegid = s.instanceIdRegid = s.positionRegid = s.pointSizeRegid = a6xx::kRegidNone;
    s.fragCoordRegid = s.faceRegid = s.sampleIdRegid = s.sampleMaskInRegid = a6xx::kRegidNone;
    for (uint32_t& ij : s.ijRegid) ij = a6xx::kRegidNone;
    for (uint32_t& c : s.colorRegid) c = a6xx::kRegidNone;
    s.depthRegid = s.sampleMaskRegid = s.stencilRefRegid = a6xx::kRegidNone;
    return s;
}

Program makeHandTessProgram(uint8_t patchKind, uint8_t cpCount, TessConfig cfg) {
    Kernel vsK = kernels::end_only;
    vsK.name = "syn_tess_vs";
    vsK.constlen = 8;
    vsK.maxReg = 1;
    vsK.localSize[0] = vsK.localSize[1] = vsK.localSize[2] = 0;

    Kernel hsK = kernels::end_only;
    hsK.name = "syn_tess_hs";
    hsK.constlen = 16;
    hsK.maxReg = 2;
    hsK.numUbos = 1;
    hsK.localSize[0] = hsK.localSize[1] = hsK.localSize[2] = 0;

    Kernel dsK = kernels::end_only;
    dsK.name = "hand_tess_ds";
    dsK.constlen = 12;
    dsK.maxReg = 1;
    dsK.localSize[0] = dsK.localSize[1] = dsK.localSize[2] = 0;

    Kernel fsK = kernels::end_only;
    fsK.name = "hand_tess_fs";
    fsK.constlen = 0;
    fsK.maxReg = 1;
    fsK.localSize[0] = fsK.localSize[1] = fsK.localSize[2] = 0;

    Stage ds = makeEmptyStage(kStageTessEval, dsK);
    ds.outputs[0] = StageOutput{kSlotPos, uint8_t(regid(0, 0)), 0, 0};
    ds.numOutputs = 1;
    ds.positionRegid = regid(0, 0);

    Stage fs = makeEmptyStage(kStageFragment, fsK);
    fs.inputs[0] = StageInput{kSlotBaryPerspPixel, uint8_t(a6xx::kRegidNone), 0, 0, 0, 0, 0, 0};
    fs.numInputs = 1;
    fs.outputs[0] = StageOutput{kFragData0, uint8_t(regid(0, 0)), 0, 0};
    fs.numOutputs = 1;
    fs.colorRegid[0] = regid(0, 0);

    Program p{};
    p.vs = ds;
    p.fs = fs;
    p.name = patchKind == 2 ? "hand_quad_tess" : "hand_tri_tess";
    p.ssboWrites = 0;
    std::string why;
    CHECK(render::link(p.vs, p.fs, &p.link, &why));

    p.tess.enabled = true;
    p.tess.patchKind = patchKind;
    p.tess.controlPoints = cpCount;
    p.tess.config = cfg;
    p.tess.vs = makeEmptyStage(kStageVertex, vsK);
    p.tess.hs = makeEmptyStage(kStageTessCtrl, hsK);
    p.tess.hasSynthesized = true;
    p.tess.vsOutputSize = 4;
    p.tess.vsPrimParamOff = 0;
    p.tess.vsPrimIdRegid = regid(0, 0);
    p.tess.hsOutputSize = 4;
    p.tess.hsInputSize = 4;
    p.tess.hsTcsVerticesOut = cpCount > 0 ? cpCount : 1;
    p.tess.hsRelPatchRegid = regid(0, 1);
    p.tess.hsInvocationRegid = regid(0, 2);
    p.tess.hsPrimParamOff = 2;
    p.tess.hsPrimMapOff = 4;
    p.tess.hsMetalUboSlot = 1;
    p.tess.dsInputSize = 4;
    p.tess.dsRelPatchRegid = regid(1, 0);
    p.tess.dsTessCoordXRegid = regid(1, 1);
    p.tess.dsPrimIdRegid = regid(1, 3);
    p.tess.dsPrimParamOff = 0;
    p.tess.dsPrimMapOff = 2;
    return p;
}

struct ParsedStream {
    std::map<uint32_t, std::vector<uint32_t>> regs;
    struct Pkt7 {
        uint32_t opcode;
        std::vector<uint32_t> payload;
    };
    std::vector<Pkt7> pkts;

    void parse(const pm4::Stream& s) {
        const auto& w = s.words();
        for (size_t i = 0; i < w.size();) {
            pm4::Header h = pm4::decode(w[i]);
            CHECK(h.kind != pm4::Header::kBad);
            if (h.kind == pm4::Header::kBad || i + 1 + h.count > w.size()) break;
            if (h.kind == pm4::Header::kRegisters) {
                for (uint32_t k = 0; k < h.count; k++) {
                    regs[h.reg + k].push_back(w[i + 1 + k]);
                }
            } else if (h.kind == pm4::Header::kCommand) {
                Pkt7 pkt{h.opcode, {}};
                pkt.payload.assign(w.begin() + ptrdiff_t(i + 1), w.begin() + ptrdiff_t(i + 1 + h.count));
                pkts.push_back(std::move(pkt));
            }
            i += 1 + h.count;
        }
    }

    bool hasReg(uint32_t r) const { return regs.find(r) != regs.end() && !regs.at(r).empty(); }
    uint32_t lastReg(uint32_t r) const {
        auto it = regs.find(r);
        return (it != regs.end() && !it->second.empty()) ? it->second.back() : 0xffffffffu;
    }
    uint64_t lastReg64(uint32_t rLo) const {
        return uint64_t(lastReg(rLo)) | (uint64_t(lastReg(rLo + 1)) << 32);
    }
    const Pkt7* findPkt(uint32_t opcode, size_t from = 0) const {
        for (size_t i = from; i < pkts.size(); i++) {
            if (pkts[i].opcode == opcode) return &pkts[i];
        }
        return nullptr;
    }
};

struct TessRig {
    TessRig() {
        auto f = std::make_unique<FakeGpu>();
        fake = f.get();
        gpu = std::make_unique<Gpu>(std::move(f));
        std::string why;
        TextureDesc td{};
        td.format = PixelFormat::kRGBA8Unorm;
        td.width = 64;
        td.height = 64;
        td.usage = kTextureUsageRenderTarget | kTextureUsageRead;
        rt = Texture::make(*gpu, td, &why);
        CHECK(rt != nullptr);
        table = newBuffer(*gpu, render::kTableBytes, &why);
        tessBo = newBuffer(*gpu, kTessTotalBoSize, &why);
        factorBuf = newBuffer(*gpu, 16384, &why);
        patchIdxBuf = newBuffer(*gpu, 4096, &why);
        cpIdxBuf = newBuffer(*gpu, 4096, &why);
        indirectBuf = newBuffer(*gpu, 4096, &why);
        vsProg = newBuffer(*gpu, 4096, &why);
        hsProg = newBuffer(*gpu, 4096, &why);
        dsProg = newBuffer(*gpu, 4096, &why);
        fsProg = newBuffer(*gpu, 4096, &why);
        CHECK(table && tessBo && factorBuf && patchIdxBuf && cpIdxBuf && indirectBuf && vsProg && hsProg && dsProg && fsProg);
    }
    FakeGpu* fake = nullptr;
    std::unique_ptr<Gpu> gpu;
    std::shared_ptr<Texture> rt;
    std::shared_ptr<Buffer> table, tessBo, factorBuf, patchIdxBuf, cpIdxBuf, indirectBuf;
    std::shared_ptr<Buffer> vsProg, hsProg, dsProg, fsProg;
};

#ifdef HAKIOS_METAL_MESA
bool readWholeFile(const char* path, std::vector<uint8_t>* out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    f.seekg(0, std::ios::end);
    const std::streamoff n = f.tellg();
    if (n <= 0) return false;
    f.seekg(0, std::ios::beg);
    out->resize(size_t(n));
    return bool(f.read(reinterpret_cast<char*>(out->data()), n));
}
#endif

}  // namespace

// ---------------------------------------------------------------------------------------------------------------------
// 1. A620 PM4 emission for triangle & quad tessellation: registers, subdraw size, draw packet, HS UBO, indexing, indirect
// ---------------------------------------------------------------------------------------------------------------------
TEST(tess_a620_pm4_triangle_and_quad_encoding) {
    TessRig rig;

    const struct Case {
        uint8_t patchKind;
        uint8_t cpCount;
        TessPartitionMode mode;
        a6xx::a6xx_tess_spacing expectedSpacing;
        uint32_t winding;
        a6xx::a6xx_tess_output expectedOut;
        bool scaleEnabled;
        float scale;
        uint32_t maxFactor;
        uint32_t cpIndexType;   // 0 none, 1 u16, 2 u32
        bool usePatchIdx;
        bool useIndirect;
    } cases[] = {
        // Triangle 3-CP, Pow2, CW, unscaled, non-indexed
        {1, 3, TessPartitionMode::kPow2, a6xx::TESS_EQUAL, 0, a6xx::TESS_CW_TRIS, false, 2.5f, 16, 0, false, false},
        // Triangle 3-CP, Integer, CCW, scaled, UInt16 CP indices + patch index buffer
        {1, 3, TessPartitionMode::kInteger, a6xx::TESS_EQUAL, 1, a6xx::TESS_CCW_TRIS, true, 0.5f, 64, 1, true, false},
        // Quad 4-CP, FractionalOdd, CW, scaled, UInt32 CP indices
        {2, 4, TessPartitionMode::kFractionalOdd, a6xx::TESS_FRACTIONAL_ODD, 0, a6xx::TESS_CW_TRIS, true, 1.75f, 32, 2, false, false},
        // Quad 16-CP (OpenSubdiv shape), FractionalEven, CCW, indirect draw
        {2, 16, TessPartitionMode::kFractionalEven, a6xx::TESS_FRACTIONAL_EVEN, 1, a6xx::TESS_CCW_TRIS, true, 1.0f, 64, 0, true, true},
    };

    for (const Case& c : cases) {
        TessConfig cfg{};
        cfg.partitionMode = c.mode;
        cfg.maxTessellationFactor = c.maxFactor;
        cfg.factorScaleEnabled = c.scaleEnabled;
        cfg.factorFormat = 0;
        cfg.cpIndexType = c.cpIndexType;
        cfg.factorStep = TessFactorStep::kPerPatch;
        cfg.outputWinding = c.winding;

        Program prog = makeHandTessProgram(c.patchKind, c.cpCount, cfg);
        RenderPass pass{};
        pass.color0 = rig.rt.get();
        pass.load = LoadAction::kDontCare;
        pass.store = StoreAction::kStore;

        Draw draw{};
        draw.viewport = {0, 0, 64, 64, 0, 1};
        draw.instanceCount = 2;
        draw.baseInstance = 3;
        draw.tess.enabled = true;
        draw.tess.patchControlPoints = c.cpCount;
        draw.tess.patchStart = 5;
        draw.tess.patchCount = 7;
        draw.tess.factorBuffer = rig.factorBuf.get();
        draw.tess.factorOffset = 64;
        draw.tess.factorInstanceStride = 128;
        draw.tess.factorScale = c.scale;
        draw.tess.tessBoAddr = rig.tessBo->gpuAddress();
        draw.tess.vsProgramAddr = rig.vsProg->gpuAddress();
        draw.tess.hsProgramAddr = rig.hsProg->gpuAddress();
        if (c.usePatchIdx) {
            draw.tess.patchIndexBuffer = rig.patchIdxBuf.get();
            draw.tess.patchIndexOffset = 16;
        }
        if (c.cpIndexType != 0) {
            draw.indexBuffer = rig.cpIdxBuf.get();
            draw.indexOffset = 32;
            draw.indexType = c.cpIndexType == 2 ? 1u : 0u;
        }
        if (c.useIndirect) {
            draw.indirect = rig.indirectBuf.get();
            draw.indirectOffset = 64;
        }

        Bindings vsb{}, fsb{};
        pm4::Stream stream;
        std::string why;
        std::memset(rig.table->contents(), 0xaa, render::kTableBytes);
        const bool ok = render::encode(stream, prog, pass, draw, vsb, fsb,
                                       rig.dsProg->gpuAddress(), rig.fsProg->gpuAddress(),
                                       rig.table->gpuAddress(), static_cast<uint8_t*>(rig.table->contents()), &why);
        if (!ok) {
            std::fprintf(stderr, "  encode failed: %s\n", why.c_str());
        }
        CHECK(ok);

        ParsedStream ps;
        ps.parse(stream);

        // PC_TESS_CNTL: spacing + output winding
        CHECK(ps.hasReg(a6xx::REG_A6XX_PC_TESS_CNTL));
        const uint32_t wantTessCntl = a6xx::pcTessCntl(c.expectedSpacing, c.expectedOut);
        CHECK_EQ(ps.lastReg(a6xx::REG_A6XX_PC_TESS_CNTL), wantTessCntl);

        // PC_TESSFACTOR_ADDR == tessBoAddr
        CHECK(ps.hasReg(a6xx::REG_A6XX_PC_TESSFACTOR_ADDR));
        CHECK_EQ(ps.lastReg64(a6xx::REG_A6XX_PC_TESSFACTOR_ADDR), rig.tessBo->gpuAddress());

        // PC_TESS_NUM_VERTEX, PC_HS_INPUT_SIZE (16B units = cpCount * vsOutputSize / 4), SP_HS_WAVE_INPUT_SIZE (256B units)
        const uint32_t patchLocalMem16b = std::max<uint32_t>(uint32_t(c.cpCount) * prog.tess.vsOutputSize / 4u, 1u);
        const uint32_t maxPatchesPerWave = 64u / std::max<uint32_t>(c.cpCount, prog.tess.hsTcsVerticesOut);
        const uint32_t patchesPerWave = std::max<uint32_t>(1u, std::min<uint32_t>(16384u / (patchLocalMem16b * 16u), maxPatchesPerWave));
        const uint32_t wantWaveInput = (patchesPerWave * patchLocalMem16b * 16u + 255u) / 256u;
        CHECK_EQ(ps.lastReg(a6xx::REG_A6XX_PC_TESS_NUM_VERTEX), uint32_t(c.cpCount));
        CHECK_EQ(ps.lastReg(a6xx::REG_A6XX_PC_HS_INPUT_SIZE), patchLocalMem16b);
        CHECK_EQ(ps.lastReg(a6xx::REG_A6XX_SP_HS_WAVE_INPUT_SIZE), wantWaveInput);

        // SP_HS / HLSQ_HS / SP_DS / HLSQ_DS / VPC_DS / PC_DS_OUT_CNTL / GRAS_DS_CL_CNTL
        CHECK(ps.hasReg(a6xx::REG_A6XX_SP_HS_CTRL_REG0));
        CHECK_EQ(ps.lastReg64(a6xx::REG_A6XX_SP_HS_OBJ_START), rig.hsProg->gpuAddress());
        CHECK(ps.hasReg(a6xx::REG_A6XX_SP_HS_CONFIG));
        CHECK(ps.hasReg(a6xx::REG_A6XX_HLSQ_HS_CNTL));
        CHECK(ps.hasReg(a6xx::REG_A6XX_SP_DS_CTRL_REG0));
        CHECK_EQ(ps.lastReg64(a6xx::REG_A6XX_SP_DS_OBJ_START), rig.dsProg->gpuAddress());
        CHECK(ps.hasReg(a6xx::REG_A6XX_SP_DS_CONFIG));
        CHECK(ps.hasReg(a6xx::REG_A6XX_HLSQ_DS_CNTL));
        CHECK(ps.hasReg(a6xx::REG_A6XX_VPC_DS_CLIP_CNTL));
        CHECK(ps.hasReg(a6xx::REG_A6XX_VPC_DS_PACK));
        CHECK(ps.hasReg(a6xx::REG_A6XX_PC_DS_OUT_CNTL));
        CHECK(ps.hasReg(a6xx::REG_A6XX_GRAS_DS_CL_CNTL));

        // VFD_CONTROL_1..3 carry HS header (REGID_INVOCATIONID) and DS tess_coord / rel_patch_id
        CHECK(ps.hasReg(a6xx::REG_A6XX_VFD_CONTROL_2));
        const uint32_t wantVfd2 = a6xx::vfdControl2(prog.tess.hsRelPatchRegid, prog.tess.hsInvocationRegid);
        CHECK_EQ(ps.lastReg(a6xx::REG_A6XX_VFD_CONTROL_2), wantVfd2);
        CHECK(ps.hasReg(a6xx::REG_A6XX_VFD_CONTROL_3));
        const uint32_t wantVfd3 = a6xx::vfdControl3(prog.tess.dsPrimIdRegid, prog.tess.dsRelPatchRegid,
                                                    prog.tess.dsTessCoordXRegid, prog.tess.dsTessCoordXRegid + 1);
        CHECK_EQ(ps.lastReg(a6xx::REG_A6XX_VFD_CONTROL_3), wantVfd3);

        // CP_SET_SUBDRAW_SIZE = subdrawPatches * cpCount (A620 Turnip tess_factor_bo / tess_param_bo subdraw budget)
        if (!c.useIndirect) {
            const uint32_t factorStride = c.patchKind == 2 ? 28u : 20u;
            const uint32_t paramBytes = std::max<uint32_t>(prog.tess.hsOutputSize * 4u, 4u);
            const uint32_t subdrawPatches = std::max<uint32_t>(1u, std::min<uint32_t>(kTessFactorBoSize / factorStride, kTessParamBoSize / paramBytes));
            const auto* sub = ps.findPkt(a6xx::CP_SET_SUBDRAW_SIZE);
            CHECK(sub != nullptr);
            if (sub != nullptr) {
                CHECK_EQ(sub->payload.size(), size_t(1));
                CHECK_EQ(sub->payload[0], subdrawPatches * uint32_t(c.cpCount));
            }
        }

        // Verify CP_LOAD_STATE6_GEOM packets exist for SB6_HS_SHADER and SB6_DS_SHADER
        bool sawHsShader = false, sawHsConst = false, sawDsShader = false, sawDsConst = false;
        for (const auto& pkt : ps.pkts) {
            if (pkt.opcode != a6xx::CP_LOAD_STATE6_GEOM || pkt.payload.empty()) continue;
            const uint32_t w0 = pkt.payload[0];
            const uint32_t block = (w0 & a6xx::CP_LOAD_STATE6_0_STATE_BLOCK__MASK) >> a6xx::CP_LOAD_STATE6_0_STATE_BLOCK__SHIFT;
            const uint32_t type = (w0 & a6xx::CP_LOAD_STATE6_0_STATE_TYPE__MASK) >> a6xx::CP_LOAD_STATE6_0_STATE_TYPE__SHIFT;
            if (block == a6xx::SB6_HS_SHADER && type == a6xx::ST6_SHADER) sawHsShader = true;
            if (block == a6xx::SB6_HS_SHADER && type == a6xx::ST6_CONSTANTS) sawHsConst = true;
            if (block == a6xx::SB6_DS_SHADER && type == a6xx::ST6_SHADER) sawDsShader = true;
            if (block == a6xx::SB6_DS_SHADER && type == a6xx::ST6_CONSTANTS) sawDsConst = true;
        }
        CHECK(sawHsShader);
        CHECK(sawHsConst);
        CHECK(sawDsShader);
        CHECK(sawDsConst);

        // Verify draw packet header carries DI_PT_PATCHES0 + cpCount, PATCH_TYPE (A6xx: 0=TESS_QUADS, 1=TESS_TRIANGLES), TESS_ENABLE
        const uint32_t wantPrimType = a6xx::DI_PT_PATCHES0 + c.cpCount;
        const uint32_t wantPatchType = c.patchKind == 2 ? uint32_t(a6xx::TESS_QUADS) : uint32_t(a6xx::TESS_TRIANGLES);
        if (c.useIndirect) {
            const auto* ind = ps.findPkt(a6xx::CP_DRAW_INDIRECT_MULTI);
            CHECK(ind != nullptr);
            if (ind != nullptr && !ind->payload.empty()) {
                const uint32_t w0 = ind->payload[0];
                CHECK_EQ(w0 & 0x3fu, wantPrimType);
                CHECK_EQ((w0 >> 12) & 0x3u, wantPatchType);
                CHECK((w0 & a6xx::CP_DRAW_INDX_OFFSET_0_TESS_ENABLE) != 0u);
            }
        } else {
            const auto* dr = ps.findPkt(a6xx::CP_DRAW_INDX_OFFSET);
            CHECK(dr != nullptr);
            if (dr != nullptr) {
                const uint32_t w0 = dr->payload[0];
                CHECK_EQ(w0 & 0x3fu, wantPrimType);
                CHECK_EQ((w0 >> 12) & 0x3u, wantPatchType);
                CHECK((w0 & a6xx::CP_DRAW_INDX_OFFSET_0_TESS_ENABLE) != 0u);
                if (c.cpIndexType != 0) {
                    CHECK_EQ(dr->payload.size(), size_t(7));
                    CHECK_EQ((w0 & a6xx::CP_DRAW_INDX_OFFSET_0_SOURCE_SELECT__MASK) >> a6xx::CP_DRAW_INDX_OFFSET_0_SOURCE_SELECT__SHIFT,
                             uint32_t(a6xx::DI_SRC_SEL_DMA));
                    const uint32_t wantIdxSz = c.cpIndexType == 2 ? a6xx::INDEX4_SIZE_32_BIT : a6xx::INDEX4_SIZE_16_BIT;
                    CHECK_EQ((w0 & a6xx::CP_DRAW_INDX_OFFSET_0_INDEX_SIZE__MASK) >> a6xx::CP_DRAW_INDX_OFFSET_0_INDEX_SIZE__SHIFT,
                             wantIdxSz);
                    const uint64_t idxAddr = uint64_t(dr->payload[4]) | (uint64_t(dr->payload[5]) << 32);
                    CHECK_EQ(idxAddr, rig.cpIdxBuf->gpuAddress() + draw.indexOffset);
                } else {
                    CHECK_EQ(dr->payload.size(), size_t(3));
                    CHECK_EQ((w0 & a6xx::CP_DRAW_INDX_OFFSET_0_SOURCE_SELECT__MASK) >> a6xx::CP_DRAW_INDX_OFFSET_0_SOURCE_SELECT__SHIFT,
                             uint32_t(a6xx::DI_SRC_SEL_AUTO_INDEX));
                    CHECK_EQ(dr->payload[1], draw.instanceCount);
                    CHECK_EQ(dr->payload[2], uint32_t(draw.tess.patchCount * c.cpCount));
                }
            }
        }

        // Verify HS Metal parameter UBO contents in table + kTableHsUboAt
        const auto* ubo = reinterpret_cast<const uint32_t*>(
            static_cast<const uint8_t*>(rig.table->contents()) + render::kTableHsUboAt);
        const uint64_t uboFactorAddr = uint64_t(ubo[0]) | (uint64_t(ubo[1]) << 32);
        CHECK_EQ(uboFactorAddr, rig.factorBuf->gpuAddress() + draw.tess.factorOffset);
        CHECK_EQ(ubo[2], draw.tess.factorInstanceStride);
        float scaleRead = 0.0f;
        std::memcpy(&scaleRead, &ubo[3], sizeof(float));
        CHECK(std::fabs(scaleRead - (c.scaleEnabled ? c.scale : 1.0f)) < 1e-6f);
        CHECK_EQ(ubo[4], draw.tess.patchStart);
        CHECK_EQ(ubo[5], draw.baseInstance);
        float maxFacRead = 0.0f;
        std::memcpy(&maxFacRead, &ubo[6], sizeof(float));
        CHECK(std::fabs(maxFacRead - float(c.maxFactor)) < 1e-6f);
        CHECK_EQ(ubo[7], c.usePatchIdx ? 1u : 0u);
        const uint64_t uboPatchIdxAddr = uint64_t(ubo[8]) | (uint64_t(ubo[9]) << 32);
        CHECK_EQ(uboPatchIdxAddr, c.usePatchIdx ? (rig.patchIdxBuf->gpuAddress() + draw.tess.patchIndexOffset) : 0ull);
    }

    // Confirm non-tessellation render::encode emits ZERO tessellation registers or subdraw packets
    {
        Program nonTess{};
        nonTess.vs = makeEmptyStage(kStageVertex, kernels::end_only);
        nonTess.vs.outputs[0] = StageOutput{kSlotPos, uint8_t(regid(0, 0)), 0, 0};
        nonTess.vs.numOutputs = 1;
        nonTess.vs.positionRegid = regid(0, 0);
        nonTess.fs = makeEmptyStage(kStageFragment, kernels::end_only);
        nonTess.fs.inputs[0] = StageInput{kSlotBaryPerspPixel, uint8_t(a6xx::kRegidNone), 0, 0, 0, 0, 0, 0};
        nonTess.fs.numInputs = 1;
        nonTess.fs.outputs[0] = StageOutput{kFragData0, uint8_t(regid(0, 0)), 0, 0};
        nonTess.fs.numOutputs = 1;
        nonTess.fs.colorRegid[0] = regid(0, 0);
        nonTess.name = "plain_vs_fs";
        std::string why;
        CHECK(render::link(nonTess.vs, nonTess.fs, &nonTess.link, &why));

        RenderPass pass{};
        pass.color0 = rig.rt.get();
        Draw draw{};
        draw.primitive = Primitive::kTriangle;
        draw.vertexCount = 3;
        draw.instanceCount = 1;
        draw.viewport = {0, 0, 64, 64, 0, 1};
        Bindings vsb{}, fsb{};
        pm4::Stream stream;
        CHECK(render::encode(stream, nonTess, pass, draw, vsb, fsb,
                             rig.vsProg->gpuAddress(), rig.fsProg->gpuAddress(),
                             rig.table->gpuAddress(), static_cast<uint8_t*>(rig.table->contents()), &why));
        ParsedStream ps;
        ps.parse(stream);
        CHECK(!ps.hasReg(a6xx::REG_A6XX_PC_TESS_CNTL));
        CHECK(!ps.hasReg(a6xx::REG_A6XX_PC_TESSFACTOR_ADDR));
        CHECK(!ps.hasReg(a6xx::REG_A6XX_SP_HS_CTRL_REG0));
        CHECK(!ps.hasReg(a6xx::REG_A6XX_SP_DS_CTRL_REG0));
        CHECK(ps.findPkt(a6xx::CP_SET_SUBDRAW_SIZE) == nullptr);
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// 2. Tessellation encoder refusal checks
// ---------------------------------------------------------------------------------------------------------------------
TEST(tess_a620_pm4_refusals) {
    TessRig rig;
    TessConfig cfg{};
    Program prog = makeHandTessProgram(1, 3, cfg);
    RenderPass pass{};
    pass.color0 = rig.rt.get();

    auto makeValidDraw = [&]() {
        Draw d{};
        d.viewport = {0, 0, 64, 64, 0, 1};
        d.instanceCount = 1;
        d.tess.enabled = true;
        d.tess.patchControlPoints = 3;
        d.tess.patchCount = 4;
        d.tess.factorBuffer = rig.factorBuf.get();
        d.tess.tessBoAddr = rig.tessBo->gpuAddress();
        d.tess.vsProgramAddr = rig.vsProg->gpuAddress();
        d.tess.hsProgramAddr = rig.hsProg->gpuAddress();
        return d;
    };
    Bindings vsb{}, fsb{};

    auto tryEncode = [&](const Program& p, const Draw& d, std::string* why) {
        pm4::Stream s;
        return render::encode(s, p, pass, d, vsb, fsb, rig.dsProg->gpuAddress(), rig.fsProg->gpuAddress(),
                              rig.table->gpuAddress(), static_cast<uint8_t*>(rig.table->contents()), why);
    };

    // Missing factor buffer
    {
        Draw d = makeValidDraw();
        d.tess.factorBuffer = nullptr;
        std::string why;
        CHECK(!tryEncode(prog, d, &why));
        CHECK(!why.empty());
    }
    // Zero patch count
    {
        Draw d = makeValidDraw();
        d.tess.patchCount = 0;
        std::string why;
        CHECK(!tryEncode(prog, d, &why));
    }
    // CP count smaller than shader's declared control points (program expects 3, draw passes 2)
    {
        Draw d = makeValidDraw();
        d.tess.patchControlPoints = 2;
        std::string why;
        CHECK(!tryEncode(prog, d, &why));
        CHECK(why.find("control point") != std::string::npos);
    }
    // Tessellation program drawn via non-patch drawPrimitives
    {
        Draw d{};
        d.primitive = Primitive::kTriangle;
        d.vertexCount = 3;
        d.viewport = {0, 0, 64, 64, 0, 1};
        std::string why;
        CHECK(!tryEncode(prog, d, &why));
    }
    // Non-tessellation program drawn via drawPatches
    {
        Program nonTess = prog;
        nonTess.tess.enabled = false;
        Draw d = makeValidDraw();
        std::string why;
        CHECK(!tryEncode(nonTess, d, &why));
    }
    // Missing tessBoAddr
    {
        Draw d = makeValidDraw();
        d.tess.tessBoAddr = 0;
        std::string why;
        CHECK(!tryEncode(prog, d, &why));
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// 3. Synthetic & real Apple post-tessellation AIR -> NIR -> ir3 (VS + HS + DS) + linkProgram
// ---------------------------------------------------------------------------------------------------------------------
#ifdef HAKIOS_METAL_MESA
TEST(tess_ir3_synthesis_and_real_metallibs) {
    // 3a. Synthetic CompiledStage tests (self-contained, no external metallib files required)
    {
        const struct SynthCase {
            const char* label;
            uint8_t patchKind;
            uint8_t cpCount;
            uint32_t cpAttrMask;
            uint32_t patchAttrMask;
            bool usesSysvals;
            TessPartitionMode mode;
            TessFactorStep step;
            bool scaleOn;
            uint32_t winding;
        } scases[] = {
            {"tri_3cp_pow2_const", 1, 3, 0x1u, 0x0u, false, TessPartitionMode::kPow2, TessFactorStep::kConstant, false, 0},
            {"tri_3cp_int_perpatch_sysval", 1, 3, 0x3u, 0x0u, true, TessPartitionMode::kInteger, TessFactorStep::kPerPatch, true, 1},
            {"quad_4cp_fracodd_perinst", 2, 4, 0x7u, 0x0u, true, TessPartitionMode::kFractionalOdd, TessFactorStep::kPerInstance, true, 0},
            {"quad_16cp_fraceven_patchattrs", 2, 16, 0x7u, 0x38u, true, TessPartitionMode::kFractionalEven, TessFactorStep::kPerPatchAndPerInstance, true, 1},
            {"tri_0cp_procedural", 1, 0, 0x0u, 0x0u, true, TessPartitionMode::kInteger, TessFactorStep::kPerPatch, false, 0},
        };

        for (const SynthCase& sc : scases) {
            CompiledStage ds{};
            ds.stage = makeEmptyStage(kStageTessEval, kernels::end_only);
            ds.stage.outputs[0] = StageOutput{kSlotPos, uint8_t(regid(0, 0)), 0, 0};
            ds.stage.numOutputs = 1;
            ds.stage.positionRegid = regid(0, 0);
            ds.name = sc.label;
            ds.tess.isTessEval = true;
            ds.tess.patchKind = sc.patchKind;
            ds.tess.controlPoints = sc.cpCount;
            ds.tess.usesPatchSysvals = sc.usesSysvals;
            ds.tess.cpAttrMask = sc.cpAttrMask;
            ds.tess.patchAttrMask = sc.patchAttrMask;
            for (uint32_t loc = 0; loc < kMaxVertexAttributes; loc++) {
                if ((sc.cpAttrMask | sc.patchAttrMask) & (1u << loc)) {
                    ds.tess.attrComponents[loc] = 4;
                    ds.tess.attrIsInt[loc] = (sc.patchAttrMask & (1u << loc)) ? 1 : 0;
                }
            }

            VertexDescriptor vd{};
            for (uint32_t loc = 0; loc < kMaxVertexAttributes; loc++) {
                if (sc.cpAttrMask & (1u << loc)) {
                    vd.attributes[loc] = {VertexFormat::kFloat4, loc * 16u, 0u};
                    vd.layouts[0] = {64u, VertexStep::kPerPatchControlPoint, 1u};
                }
                if (sc.patchAttrMask & (1u << loc)) {
                    vd.attributes[loc] = {VertexFormat::kUInt4, loc * 16u, 1u};
                    vd.layouts[1] = {64u, VertexStep::kPerPatch, 1u};
                }
            }

            TessConfig cfg{};
            cfg.partitionMode = sc.mode;
            cfg.maxTessellationFactor = 64;
            cfg.factorScaleEnabled = sc.scaleOn;
            cfg.factorFormat = 0;
            cfg.factorStep = sc.step;
            cfg.outputWinding = sc.winding;

            Program::TessInfo out{};
            out.enabled = true;
            out.patchKind = ds.tess.patchKind;
            out.controlPoints = ds.tess.controlPoints;
            out.usesPatchSysvals = ds.tess.usesPatchSysvals;
            out.cpAttrMask = ds.tess.cpAttrMask;
            out.patchAttrMask = ds.tess.patchAttrMask;
            std::string why;
            const bool ok = compileTessPipelineStages(ds, vd, cfg, &out, &why);
            if (!ok) {
                std::fprintf(stderr, "  compileTessPipelineStages(%s) failed: %s\n", sc.label, why.c_str());
            }
            CHECK(ok);
            CHECK(out.hasSynthesized);
            CHECK(out.vs.k.numWords > 0);
            CHECK(out.hs.k.numWords > 0);
            CHECK(out.hsInvocationRegid != a6xx::kRegidNone);
            CHECK_EQ(out.hsTcsVerticesOut, uint32_t(sc.cpCount > 0 ? sc.cpCount : 1));
            CHECK(out.hsPrimParamOff >= 0);
            if (sc.patchAttrMask != 0) {
                CHECK_EQ(out.numPatchAttrs, 3u);
            }
        }
    }

    // 3b. Real Apple iOS 27 post-tessellation shaders (when host metallib corpus is present)
    const struct RealCase {
        const char* metallibPath;
        const char* fnName;
        uint8_t expectedKind;
        uint8_t expectedCp;
        bool expectPatchAttrs;
    } rcases[] = {
        {"/home/rorya/redfin27-work/metallibs/VFX-default.metallib", "debug_post_tessellation_vert", 1, 3, false},
        {"/home/rorya/redfin27-work/metallibs/SceneKit-default.metallib", "standard_post_tessellation_vert", 1, 3, false},
        {"/home/rorya/redfin27-work/metallibs/CoreRE-default.metallib", "vsRealityPbrOpenSubdiv", 2, 16, true},
    };

    TessRig rig;
    for (const RealCase& rc : rcases) {
        std::vector<uint8_t> libBytes;
        if (!readWholeFile(rc.metallibPath, &libBytes)) continue;
        MetalLibrary lib;
        if (!lib.parse(libBytes.data(), libBytes.size())) continue;
        const MetalFunction* fn = lib.find(rc.fnName);
        CHECK(fn != nullptr);
        if (fn == nullptr) continue;
        const uint8_t* bc = nullptr;
        uint64_t bcLen = 0;
        CHECK(lib.bitcode(*fn, &bc, &bcLen));
        if (bc == nullptr || bcLen == 0) continue;

        std::string why;
        auto ds = compileStage(bc, bcLen, &why);
        if (!ds) std::fprintf(stderr, "  compileStage(%s) failed: %s\n", rc.fnName, why.c_str());
        CHECK(ds != nullptr);
        if (!ds) continue;

        CHECK_EQ(ds->stage.kind, kStageTessEval);
        CHECK(ds->tess.isTessEval);
        CHECK_EQ(ds->tess.patchKind, rc.expectedKind);
        CHECK_EQ(ds->tess.controlPoints, rc.expectedCp);
        CHECK(ds->tess.cpAttrMask != 0u);
        if (rc.expectPatchAttrs) CHECK(ds->tess.patchAttrMask != 0u);
        CHECK(ds->tess.dsTessCoordXRegid != a6xx::kRegidNone);
        CHECK(ds->tess.dsRelPatchRegid != a6xx::kRegidNone);

        // Synthesize VS + HS for this real Apple DS
        VertexDescriptor vd{};
        for (uint32_t loc = 0; loc < kMaxVertexAttributes; loc++) {
            if (ds->tess.cpAttrMask & (1u << loc)) {
                vd.attributes[loc] = {VertexFormat::kFloat4, (loc & 15u) * 16u, 0u};
                vd.layouts[0] = {256u, VertexStep::kPerPatchControlPoint, 1u};
            } else if (ds->tess.patchAttrMask & (1u << loc)) {
                vd.attributes[loc] = {VertexFormat::kUInt4, (loc & 15u) * 16u, 1u};
                vd.layouts[1] = {256u, VertexStep::kPerPatch, 1u};
            }
        }
        TessConfig cfg{};
        cfg.partitionMode = TessPartitionMode::kFractionalOdd;
        cfg.maxTessellationFactor = 64;
        cfg.factorScaleEnabled = true;
        cfg.factorStep = TessFactorStep::kPerPatch;
        cfg.outputWinding = 0;

        Program::TessInfo ti{};
        ti.enabled = true;
        ti.patchKind = ds->tess.patchKind;
        ti.controlPoints = ds->tess.controlPoints;
        ti.usesPatchSysvals = ds->tess.usesPatchSysvals;
        ti.cpAttrMask = ds->tess.cpAttrMask;
        ti.patchAttrMask = ds->tess.patchAttrMask;
        ti.dsInputSize = ds->tess.dsInputSize;
        ti.dsRelPatchRegid = ds->tess.dsRelPatchRegid;
        ti.dsTessCoordXRegid = ds->tess.dsTessCoordXRegid;
        ti.dsPrimIdRegid = ds->tess.dsPrimIdRegid;
        ti.dsPrimParamOff = ds->tess.dsPrimParamOff;
        ti.dsPrimMapOff = ds->tess.dsPrimMapOff;
        CHECK(compileTessPipelineStages(*ds, vd, cfg, &ti, &why));
        CHECK(ti.hasSynthesized);
        CHECK(ti.vs.k.numWords > 0);
        CHECK(ti.hs.k.numWords > 0);

        // Link with a minimal fragment stage & encode a complete A620 PM4 draw stream
        Program prog{};
        prog.vs = ds->stage;
        prog.fs = makeEmptyStage(kStageFragment, kernels::end_only);
        prog.fs.inputs[0] = StageInput{kSlotBaryPerspPixel, uint8_t(a6xx::kRegidNone), 0, 0, 0, 0, 0, 0};
        prog.fs.numInputs = 1;
        prog.fs.outputs[0] = StageOutput{kFragData0, uint8_t(regid(0, 0)), 0, 0};
        prog.fs.numOutputs = 1;
        prog.fs.colorRegid[0] = regid(0, 0);
        prog.name = rc.fnName;
        prog.vertexDescriptor = vd;
        prog.tess = ti;
        CHECK(render::link(prog.vs, prog.fs, &prog.link, &why));

        RenderPass pass{};
        pass.color0 = rig.rt.get();
        Draw draw{};
        draw.viewport = {0, 0, 64, 64, 0, 1};
        draw.instanceCount = 1;
        draw.tess.enabled = true;
        draw.tess.patchControlPoints = rc.expectedCp;
        draw.tess.patchCount = 2;
        draw.tess.factorBuffer = rig.factorBuf.get();
        draw.tess.tessBoAddr = rig.tessBo->gpuAddress();
        draw.tess.vsProgramAddr = rig.vsProg->gpuAddress();
        draw.tess.hsProgramAddr = rig.hsProg->gpuAddress();

        Bindings vsb{}, fsb{};
        vsb.buffers.resize(kMaxVertexBuffers);
        for (uint32_t b = 0; b < kMaxVertexBuffers; b++) vsb.buffers[b] = Binding{rig.factorBuf.get(), 0};
        pm4::Stream stream;
        const bool encOk = render::encode(stream, prog, pass, draw, vsb, fsb,
                                          rig.dsProg->gpuAddress(), rig.fsProg->gpuAddress(),
                                          rig.table->gpuAddress(), static_cast<uint8_t*>(rig.table->contents()), &why);
        if (!encOk) std::fprintf(stderr, "  encode(%s) failed: %s\n", rc.fnName, why.c_str());
        CHECK(encOk);
        ParsedStream ps;
        ps.parse(stream);
        CHECK(ps.hasReg(a6xx::REG_A6XX_PC_TESS_CNTL));
        CHECK(ps.hasReg(a6xx::REG_A6XX_PC_TESSFACTOR_ADDR));
        CHECK(ps.findPkt(a6xx::CP_SET_SUBDRAW_SIZE) != nullptr);
    }
}
#endif

// ---------------------------------------------------------------------------------------------------------------------
// 4. C API round-trip (set_tessellation, is_tessellation, factor buffer/scale, draw_patches, draw_indexed_patches)
// ---------------------------------------------------------------------------------------------------------------------
TEST(tess_c_api_roundtrip) {
    hakios_metal_device* dev = hakios_metal_open_fake();
    CHECK(dev != nullptr);
    hakios_metal_queue* q = hakios_metal_queue_new(dev);
    CHECK(q != nullptr);
    hakios_metal_buffer* facBuf = hakios_metal_buffer_new(dev, 4096);
    hakios_metal_buffer* cpIdxBuf = hakios_metal_buffer_new(dev, 4096);
    hakios_metal_buffer* patchIdxBuf = hakios_metal_buffer_new(dev, 4096);
    hakios_metal_buffer* vtxBuf = hakios_metal_buffer_new(dev, 4096);
    hakios_metal_texture* rt = hakios_metal_texture_new(dev, 2, 70, 64, 64, 4);
    CHECK(facBuf && cpIdxBuf && patchIdxBuf && vtxBuf && rt);

    // Null / invalid program checks
    CHECK_EQ(hakios_metal_program_is_tessellation(nullptr), 0);
    CHECK_EQ(hakios_metal_program_set_tessellation(nullptr, 0, 16, 0, 0, 0, 0, 0), -1);

    // Real C API round-trip with VFX debug_post_tessellation_vert + null/minimal FS if host metallib is present
#ifdef HAKIOS_METAL_MESA
    std::vector<uint8_t> libBytes;
    if (readWholeFile("/home/rorya/redfin27-work/metallibs/VFX-default.metallib", &libBytes)) {
        MetalLibrary lib;
        if (lib.parse(libBytes.data(), libBytes.size())) {
            const MetalFunction* fn = lib.find("debug_post_tessellation_vert");
            CHECK(fn != nullptr);
            const uint8_t* bc = nullptr;
            uint64_t bcLen = 0;
            if (fn != nullptr && lib.bitcode(*fn, &bc, &bcLen)) {
                // Depth-only (NULL FS) links cleanly with any post-tessellation VS through the C API
                hakios_metal_program* prog = hakios_metal_program_new_bitcode(bc, bcLen, nullptr, 0, 70);
                if (prog == nullptr) {
                    std::fprintf(stderr, "  program_new_bitcode failed: %s\n", hakios_metal_error());
                }
                CHECK(prog != nullptr);
                if (prog != nullptr) {
                    CHECK_EQ(hakios_metal_program_is_tessellation(prog), 1);

                    // Validation refusals
                    CHECK_EQ(hakios_metal_program_set_tessellation(prog, 9, 16, 0, 0, 0, 0, 0), -1);   // bad partition mode
                    CHECK_EQ(hakios_metal_program_set_tessellation(prog, 0, 0, 0, 0, 0, 0, 0), -1);    // max factor 0
                    CHECK_EQ(hakios_metal_program_set_tessellation(prog, 0, 65, 0, 0, 0, 0, 0), -1);   // max factor > 64
                    CHECK_EQ(hakios_metal_program_set_tessellation(prog, 0, 16, 0, 1, 0, 0, 0), -1);   // bad format
                    CHECK_EQ(hakios_metal_program_set_tessellation(prog, 0, 16, 0, 0, 3, 0, 0), -1);   // bad cp index type
                    CHECK_EQ(hakios_metal_program_set_tessellation(prog, 0, 16, 0, 0, 0, 4, 0), -1);   // bad step function
                    CHECK_EQ(hakios_metal_program_set_tessellation(prog, 0, 16, 0, 0, 0, 0, 2), -1);   // bad winding

                    // Set vertex descriptor for attribute 0 (per-patch control point float4)
                    CHECK_EQ(hakios_metal_program_set_vertex_attribute(prog, 0, 31 /*Float4*/, 0, 0), 0);
                    CHECK_EQ(hakios_metal_program_set_vertex_layout(prog, 0, 16, 4 /*PerPatchControlPoint*/, 1), 0);

                    // Valid tessellation configuration (fractionalOdd, maxFactor 64, scale on, UInt16 CP indices, perPatch, CCW)
                    CHECK_EQ(hakios_metal_program_set_tessellation(prog, 2, 64, 1, 0, 1, 1, 1), 0);

                    hakios_metal_render_pass rp{};
                    rp.color0 = rt;
                    rp.load_action = 0;
                    rp.store_action = 1;
                    hakios_metal_viewport vp{0, 0, 64, 64, 0, 1};
                    hakios_metal_buffer* vsBufs[4] = {vtxBuf, vtxBuf, vtxBuf, vtxBuf};
                    uint64_t vsOffs[4] = {0, 0, 0, 0};

                    // Without factor buffer set -> draw_patches must refuse
                    hakios_metal_cb* cbBad = hakios_metal_cb_new(q);
                    CHECK_EQ(hakios_metal_cb_draw_patches(cbBad, prog, &rp, &vp, nullptr, 3, 0, 2,
                                                          nullptr, 0, 1, 0, vsBufs, vsOffs, 4,
                                                          nullptr, nullptr, 0, nullptr, 0, nullptr, 0), -1);
                    hakios_metal_cb_free(cbBad);

                    // With factor buffer & scale set -> draw_patches and draw_indexed_patches encode cleanly (return 0)
                    hakios_metal_cb* cb = hakios_metal_cb_new(q);
                    hakios_metal_cb_set_tessellation_factor_buffer(cb, facBuf, 64, 32);
                    hakios_metal_cb_set_tessellation_factor_scale(cb, 1.5f);
                    CHECK_EQ(hakios_metal_cb_draw_patches(cb, prog, &rp, &vp, nullptr, 3, 1, 4,
                                                          patchIdxBuf, 16, 2, 0, vsBufs, vsOffs, 4,
                                                          nullptr, nullptr, 0, nullptr, 0, nullptr, 0), 0);
                    CHECK_EQ(hakios_metal_cb_draw_indexed_patches(cb, prog, &rp, &vp, nullptr, 3, 0, 4,
                                                                  patchIdxBuf, 16, cpIdxBuf, 32, 1, 0,
                                                                  vsBufs, vsOffs, 4,
                                                                  nullptr, nullptr, 0, nullptr, 0, nullptr, 0), 0);
                    // encoder_end clears sticky factor buffer, so a draw in a new encoder without re-setting it refuses
                    hakios_metal_cb_encoder_end(cb);
                    CHECK_EQ(hakios_metal_cb_draw_patches(cb, prog, &rp, &vp, nullptr, 3, 0, 2,
                                                          nullptr, 0, 1, 0, vsBufs, vsOffs, 4,
                                                          nullptr, nullptr, 0, nullptr, 0, nullptr, 0), -1);
                    hakios_metal_cb_free(cb);
                    hakios_metal_program_free(prog);
                }
            }
        }
    }
#endif

    hakios_metal_texture_free(rt);
    hakios_metal_buffer_free(vtxBuf);
    hakios_metal_buffer_free(patchIdxBuf);
    hakios_metal_buffer_free(cpIdxBuf);
    hakios_metal_buffer_free(facBuf);
    hakios_metal_queue_free(q);
    hakios_metal_close(dev);
}
