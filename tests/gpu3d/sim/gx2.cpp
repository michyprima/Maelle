// The GX2 functions that need no GPU: those that pack state into registers or get it back out, that work on memory alone, or
// that are made of other ones. What the GPU itself does is in latte.cpp. Registers are packed as Cemu's source, v2.6 (MPL 2.0),
// has their fields and GX2's functions; README.md says which of these were compared with a console
// Copyright 2026 michyprima

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <malloc.h>
#include <thread>
#include <coreinit/systeminfo.h>
#include <coreinit/core.h>
#include <gx2/aperture.h>
#include <gx2/clear.h>
#include <gx2/context.h>
#include <gx2/debug.h>
#include <gx2/display.h>
#include <gx2/displaylist.h>
#include <gx2/draw.h>
#include <gx2/event.h>
#include <gx2/mem.h>
#include <gx2/registers.h>
#include <gx2/sampler.h>
#include <gx2/shaders.h>
#include <gx2/state.h>
#include <gx2/surface.h>
#include <gx2/swap.h>
#include <gx2/temp.h>
#include <gx2/tessellation.h>
#include <gx2/texture.h>
#include <gx2r/buffer.h>
#include <gx2r/displaylist.h>
#include <gx2r/draw.h>
#include <gx2r/mem.h>
#include <gx2r/surface.h>

extern "C" {
void LatteSetRegisters(uint32_t first, const uint32_t *values, uint32_t count);
void LatteStop(const char *why);
void LatteSetupContext(GX2ContextState *state);
void LatteBeginList(void *list, uint32_t size);
uint32_t LatteEndList();
void LatteCopyList(const void *list, uint32_t size);
void LatteCallList(const void *list, uint32_t size);
void LatteMipPlace(const GX2Surface *surface, uint32_t level, uint32_t *place);
}

static uint32_t bits(float value) { uint32_t v; memcpy(&v, &value, 4); return v; }
static float number(uint32_t value) { float v; memcpy(&v, &value, 4); return v; }
static uint32_t field(uint32_t reg, int first, int count) { return (reg >> first) & ((1u << count) - 1); }
// Sizes in eighths of a pixel, which are halves of them in sixteenths, without what's below that
static uint32_t eighths(float size) { return uint32_t(std::min(size * 8.0f, 65535.0f)); }

extern "C" {

// ---------------------------------------------------------------------------------------------------------------------
// State, as the registers it goes in

void GX2InitAlphaTestReg(GX2AlphaTestReg *reg, BOOL alphaTest, GX2CompareFunction func, float ref) {
    reg->sx_alpha_test_control = (func & 7) | (alphaTest ? 1 << 3 : 0);
    reg->sx_alpha_ref = bits(ref);
}
void GX2GetAlphaTestReg(const GX2AlphaTestReg *reg, BOOL *alphaTest, GX2CompareFunction *func, float *ref) {
    *alphaTest = field(reg->sx_alpha_test_control, 3, 1);
    *func = GX2CompareFunction(field(reg->sx_alpha_test_control, 0, 3));
    *ref = number(reg->sx_alpha_ref);
}
void GX2SetAlphaTestReg(const GX2AlphaTestReg *reg) {
    LatteSetRegisters(0xA104, &reg->sx_alpha_test_control, 1);
    LatteSetRegisters(0xA10E, &reg->sx_alpha_ref, 1);
}
void GX2SetAlphaTest(BOOL alphaTest, GX2CompareFunction func, float ref) {
    GX2AlphaTestReg reg;
    GX2InitAlphaTestReg(&reg, alphaTest, func, ref);
    GX2SetAlphaTestReg(&reg);
}

void GX2InitBlendConstantColorReg(GX2BlendConstantColorReg *reg, float red, float green, float blue, float alpha) {
    *reg = { red, green, blue, alpha };
}
void GX2GetBlendConstantColorReg(GX2BlendConstantColorReg *reg, float *red, float *green, float *blue, float *alpha) {
    *red = reg->red; *green = reg->green; *blue = reg->blue; *alpha = reg->alpha;
}
void GX2SetBlendConstantColorReg(const GX2BlendConstantColorReg *reg) { LatteSetRegisters(0xA105, (const uint32_t*)reg, 4); }
void GX2SetBlendConstantColor(float red, float green, float blue, float alpha) {
    GX2BlendConstantColorReg reg;
    GX2InitBlendConstantColorReg(&reg, red, green, blue, alpha);
    GX2SetBlendConstantColorReg(&reg);
}

void GX2InitBlendControlReg(GX2BlendControlReg *reg, GX2RenderTarget target, GX2BlendMode colorSrc, GX2BlendMode colorDst,
        GX2BlendCombineMode colorCombine, BOOL useAlpha, GX2BlendMode alphaSrc, GX2BlendMode alphaDst, GX2BlendCombineMode alphaCombine) {
    reg->target = target;
    reg->cb_blend_control = (colorSrc & 31) | (colorCombine & 7) << 5 | (colorDst & 31) << 8 | (alphaSrc & 31) << 16 |
        (alphaCombine & 7) << 21 | (alphaDst & 31) << 24 | (useAlpha ? 1 << 29 : 0);
}
void GX2GetBlendControlReg(GX2BlendControlReg *reg, GX2RenderTarget *target, GX2BlendMode *colorSrc, GX2BlendMode *colorDst,
        GX2BlendCombineMode *colorCombine, BOOL *useAlpha, GX2BlendMode *alphaSrc, GX2BlendMode *alphaDst, GX2BlendCombineMode *alphaCombine) {
    uint32_t v = reg->cb_blend_control;
    *target = reg->target;
    *colorSrc = GX2BlendMode(field(v, 0, 5)); *colorDst = GX2BlendMode(field(v, 8, 5));
    *colorCombine = GX2BlendCombineMode(field(v, 5, 3));
    *useAlpha = field(v, 29, 1);
    *alphaSrc = GX2BlendMode(field(v, 16, 5)); *alphaDst = GX2BlendMode(field(v, 24, 5));
    *alphaCombine = GX2BlendCombineMode(field(v, 21, 3));
}
void GX2SetBlendControlReg(const GX2BlendControlReg *reg) { LatteSetRegisters(0xA1E0 + reg->target, &reg->cb_blend_control, 1); }
void GX2SetBlendControl(GX2RenderTarget target, GX2BlendMode colorSrc, GX2BlendMode colorDst, GX2BlendCombineMode colorCombine,
        BOOL useAlpha, GX2BlendMode alphaSrc, GX2BlendMode alphaDst, GX2BlendCombineMode alphaCombine) {
    GX2BlendControlReg reg;
    GX2InitBlendControlReg(&reg, target, colorSrc, colorDst, colorCombine, useAlpha, alphaSrc, alphaDst, alphaCombine);
    GX2SetBlendControlReg(&reg);
}

void GX2InitColorControlReg(GX2ColorControlReg *reg, GX2LogicOp rop3, uint8_t blendEnable, BOOL multiWrite, BOOL colorWrite) {
    reg->cb_color_control = (multiWrite ? 1 << 1 : 0) | (colorWrite ? 0 : 1 << 4) | blendEnable << 8 | (rop3 & 0xFF) << 16;
}
void GX2GetColorControlReg(GX2ColorControlReg *reg, GX2LogicOp *rop3, uint8_t *blendEnable, BOOL *multiWrite, BOOL *colorWrite) {
    uint32_t v = reg->cb_color_control;
    *rop3 = GX2LogicOp(field(v, 16, 8));
    *blendEnable = field(v, 8, 8);
    *multiWrite = field(v, 1, 1);
    *colorWrite = !field(v, 4, 3);
}
void GX2SetColorControlReg(const GX2ColorControlReg *reg) { LatteSetRegisters(0xA202, &reg->cb_color_control, 1); }
void GX2SetColorControl(GX2LogicOp rop3, uint8_t blendEnable, BOOL multiWrite, BOOL colorWrite) {
    GX2ColorControlReg reg;
    GX2InitColorControlReg(&reg, rop3, blendEnable, multiWrite, colorWrite);
    GX2SetColorControlReg(&reg);
}

void GX2InitDepthStencilControlReg(GX2DepthStencilControlReg *reg, BOOL depthTest, BOOL depthWrite, GX2CompareFunction depthCompare,
        BOOL stencilTest, BOOL backStencil, GX2CompareFunction func, GX2StencilFunction zPass, GX2StencilFunction zFail,
        GX2StencilFunction fail, GX2CompareFunction backFunc, GX2StencilFunction backZPass, GX2StencilFunction backZFail,
        GX2StencilFunction backFail) {
    reg->db_depth_control = (stencilTest ? 1 : 0) | (depthTest ? 1 << 1 : 0) | (depthWrite ? 1 << 2 : 0) | (depthCompare & 7) << 4 |
        (backStencil ? 1 << 7 : 0) | (func & 7) << 8 | (fail & 7) << 11 | (zPass & 7) << 14 | (zFail & 7) << 17 |
        (backFunc & 7) << 20 | (backFail & 7) << 23 | (backZPass & 7) << 26 | uint32_t(backZFail & 7) << 29;
}
void GX2GetDepthStencilControlReg(GX2DepthStencilControlReg *reg, BOOL *depthTest, BOOL *depthWrite, GX2CompareFunction *depthCompare,
        BOOL *stencilTest, BOOL *backStencil, GX2CompareFunction *func, GX2StencilFunction *zPass, GX2StencilFunction *zFail,
        GX2StencilFunction *fail, GX2CompareFunction *backFunc, GX2StencilFunction *backZPass, GX2StencilFunction *backZFail,
        GX2StencilFunction *backFail) {
    uint32_t v = reg->db_depth_control;
    *depthTest = field(v, 1, 1);
    *depthWrite = field(v, 2, 1);
    *depthCompare = GX2CompareFunction(field(v, 4, 3));
    *stencilTest = field(v, 0, 1);
    *backStencil = field(v, 7, 1);
    *func = GX2CompareFunction(field(v, 8, 3));
    *zPass = GX2StencilFunction(field(v, 14, 3)); *zFail = GX2StencilFunction(field(v, 17, 3)); *fail = GX2StencilFunction(field(v, 11, 3));
    *backFunc = GX2CompareFunction(field(v, 20, 3));
    *backZPass = GX2StencilFunction(field(v, 26, 3)); *backZFail = GX2StencilFunction(field(v, 29, 3)); *backFail = GX2StencilFunction(field(v, 23, 3));
}
void GX2SetDepthStencilControlReg(const GX2DepthStencilControlReg *reg) { LatteSetRegisters(0xA200, &reg->db_depth_control, 1); }
void GX2SetDepthStencilControl(BOOL depthTest, BOOL depthWrite, GX2CompareFunction depthCompare, BOOL stencilTest, BOOL backStencil,
        GX2CompareFunction func, GX2StencilFunction zPass, GX2StencilFunction zFail, GX2StencilFunction fail, GX2CompareFunction backFunc,
        GX2StencilFunction backZPass, GX2StencilFunction backZFail, GX2StencilFunction backFail) {
    GX2DepthStencilControlReg reg;
    GX2InitDepthStencilControlReg(&reg, depthTest, depthWrite, depthCompare, stencilTest, backStencil, func, zPass, zFail, fail,
        backFunc, backZPass, backZFail, backFail);
    GX2SetDepthStencilControlReg(&reg);
}
void GX2SetDepthOnlyControl(BOOL depthTest, BOOL depthWrite, GX2CompareFunction depthCompare) {
    const GX2CompareFunction never = GX2_COMPARE_FUNC_NEVER;
    const GX2StencilFunction keep = GX2_STENCIL_FUNCTION_KEEP;
    GX2SetDepthStencilControl(depthTest, depthWrite, depthCompare, FALSE, FALSE, never, keep, keep, keep, never, keep, keep, keep);
}

void GX2InitStencilMaskReg(GX2StencilMaskReg *reg, uint8_t mask, uint8_t writeMask, uint8_t ref, uint8_t backMask, uint8_t backWriteMask,
        uint8_t backRef) {
    reg->db_stencilrefmask = ref | mask << 8 | writeMask << 16;
    reg->db_stencilrefmask_bf = backRef | backMask << 8 | backWriteMask << 16;
}
void GX2GetStencilMaskReg(GX2StencilMaskReg *reg, uint8_t *mask, uint8_t *writeMask, uint8_t *ref, uint8_t *backMask,
        uint8_t *backWriteMask, uint8_t *backRef) {
    // The console gives the two masks back the wrong way around
    *ref = reg->db_stencilrefmask; *writeMask = reg->db_stencilrefmask >> 8; *mask = reg->db_stencilrefmask >> 16;
    *backRef = reg->db_stencilrefmask_bf; *backWriteMask = reg->db_stencilrefmask_bf >> 8; *backMask = reg->db_stencilrefmask_bf >> 16;
}
void GX2SetStencilMaskReg(const GX2StencilMaskReg *reg) {
    LatteSetRegisters(0xA10C, &reg->db_stencilrefmask, 1);
    LatteSetRegisters(0xA10D, &reg->db_stencilrefmask_bf, 1);
}
void GX2SetStencilMask(uint8_t mask, uint8_t writeMask, uint8_t ref, uint8_t backMask, uint8_t backWriteMask, uint8_t backRef) {
    GX2StencilMaskReg reg;
    GX2InitStencilMaskReg(&reg, mask, writeMask, ref, backMask, backWriteMask, backRef);
    GX2SetStencilMaskReg(&reg);
}

void GX2InitLineWidthReg(GX2LineWidthReg *reg, float width) { reg->pa_su_line_cntl = eighths(width); }
void GX2GetLineWidthReg(GX2LineWidthReg *reg, float *width) { *width = field(reg->pa_su_line_cntl, 0, 16) / 8.0f; }
void GX2SetLineWidthReg(const GX2LineWidthReg *reg) { LatteSetRegisters(0xA282, &reg->pa_su_line_cntl, 1); }
void GX2SetLineWidth(float width) {
    GX2LineWidthReg reg;
    GX2InitLineWidthReg(&reg, width);
    GX2SetLineWidthReg(&reg);
}

void GX2InitPointSizeReg(GX2PointSizeReg *reg, float width, float height) { reg->pa_su_point_size = eighths(height) | eighths(width) << 16; }
void GX2GetPointSizeReg(GX2PointSizeReg *reg, float *width, float *height) {
    // The console gives these back the wrong way around too, and in whole pixels
    *width = (reg->pa_su_point_size & 0xFFFF) >> 3;
    *height = reg->pa_su_point_size >> 19;
}
void GX2SetPointSizeReg(const GX2PointSizeReg *reg) { LatteSetRegisters(0xA280, &reg->pa_su_point_size, 1); }
void GX2SetPointSize(float width, float height) {
    GX2PointSizeReg reg;
    GX2InitPointSizeReg(&reg, width, height);
    GX2SetPointSizeReg(&reg);
}

void GX2InitScissorReg(GX2ScissorReg *reg, uint32_t x, uint32_t y, uint32_t width, uint32_t height) {
    const uint32_t most = 8192;
    reg->pa_sc_generic_scissor_tl = std::min(x, most) | std::min(y, most) << 16 | 1u << 31; // Not moved by a window's offset
    reg->pa_sc_generic_scissor_br = std::min(x + width, most) | std::min(y + height, most) << 16;
}
void GX2GetScissorReg(GX2ScissorReg *reg, uint32_t *x, uint32_t *y, uint32_t *width, uint32_t *height) {
    *x = field(reg->pa_sc_generic_scissor_tl, 0, 15);
    *y = field(reg->pa_sc_generic_scissor_tl, 16, 15);
    *width = field(reg->pa_sc_generic_scissor_br, 0, 15) - *x;
    *height = field(reg->pa_sc_generic_scissor_br, 16, 15) - *y;
}
void GX2SetScissorReg(const GX2ScissorReg *reg) { LatteSetRegisters(0xA090, &reg->pa_sc_generic_scissor_tl, 2); }
void GX2SetScissor(uint32_t x, uint32_t y, uint32_t width, uint32_t height) {
    GX2ScissorReg reg;
    GX2InitScissorReg(&reg, x, y, width, height);
    GX2SetScissorReg(&reg);
}

void GX2InitTargetChannelMasksReg(GX2TargetChannelMaskReg *reg, GX2ChannelMask m0, GX2ChannelMask m1, GX2ChannelMask m2,
        GX2ChannelMask m3, GX2ChannelMask m4, GX2ChannelMask m5, GX2ChannelMask m6, GX2ChannelMask m7) {
    const GX2ChannelMask masks[8] = { m0, m1, m2, m3, m4, m5, m6, m7 };
    reg->cb_target_mask = 0;
    for (int i = 0; i < 8; i++) reg->cb_target_mask |= uint32_t(masks[i] & 15) << (i * 4);
}
void GX2GetTargetChannelMasksReg(GX2TargetChannelMaskReg *reg, GX2ChannelMask *m0, GX2ChannelMask *m1, GX2ChannelMask *m2,
        GX2ChannelMask *m3, GX2ChannelMask *m4, GX2ChannelMask *m5, GX2ChannelMask *m6, GX2ChannelMask *m7) {
    GX2ChannelMask *const masks[8] = { m0, m1, m2, m3, m4, m5, m6, m7 };
    for (int i = 0; i < 8; i++) *masks[i] = GX2ChannelMask(field(reg->cb_target_mask, i * 4, 4));
}
void GX2SetTargetChannelMasksReg(const GX2TargetChannelMaskReg *reg) { LatteSetRegisters(0xA08E, &reg->cb_target_mask, 1); }
void GX2SetTargetChannelMasks(GX2ChannelMask m0, GX2ChannelMask m1, GX2ChannelMask m2, GX2ChannelMask m3, GX2ChannelMask m4,
        GX2ChannelMask m5, GX2ChannelMask m6, GX2ChannelMask m7) {
    GX2TargetChannelMaskReg reg;
    GX2InitTargetChannelMasksReg(&reg, m0, m1, m2, m3, m4, m5, m6, m7);
    GX2SetTargetChannelMasksReg(&reg);
}

void GX2InitViewportReg(GX2ViewportReg *reg, float x, float y, float width, float height, float nearZ, float farZ) {
    float scale[2] = { width * 0.5f, height * -0.5f }, offset[2] = { x + width * 0.5f, y + height * 0.5f };
    reg->pa_cl_vport_xscale = bits(scale[0]); reg->pa_cl_vport_xoffset = bits(offset[0]);
    reg->pa_cl_vport_yscale = bits(scale[1]); reg->pa_cl_vport_yoffset = bits(offset[1]);
    reg->pa_cl_vport_zscale = bits((farZ - nearZ) * 0.5f); reg->pa_cl_vport_zoffset = bits((farZ + nearZ) * 0.5f);
    // How far past the view things get before they're clipped, and dropped. This rounds as the console does, from the edge that's
    // further from 0; the simulator doesn't use it
    auto clip = [](float start, float size, float middle) {
        // Volatile, or the compiler puts the sums in another order
        volatile float half = size * 0.5f, edge = middle < 0 ? -start : start + size, room = 8192.0f - edge;
        room = room + half;
        return bits(room / half);
    };
    reg->pa_cl_gb_vert_clip_adj = clip(y, height, offset[1]); reg->pa_cl_gb_vert_disc_adj = bits(1.0f);
    reg->pa_cl_gb_horz_clip_adj = clip(x, width, offset[0]); reg->pa_cl_gb_horz_disc_adj = bits(1.0f);
    reg->pa_sc_vport_zmin = bits(std::min(nearZ, farZ)); reg->pa_sc_vport_zmax = bits(std::max(nearZ, farZ));
}
void GX2GetViewportReg(GX2ViewportReg *reg, float *x, float *y, float *width, float *height, float *nearZ, float *farZ) {
    float xs = number(reg->pa_cl_vport_xscale), ys = number(reg->pa_cl_vport_yscale);
    float zs = number(reg->pa_cl_vport_zscale), zo = number(reg->pa_cl_vport_zoffset);
    *width = xs * 2.0f; *height = ys * -2.0f;
    *x = number(reg->pa_cl_vport_xoffset) - xs; *y = number(reg->pa_cl_vport_yoffset) + ys;
    *nearZ = zo - zs; *farZ = zo + zs;
}
void GX2SetViewportReg(const GX2ViewportReg *reg) {
    LatteSetRegisters(0xA10F, &reg->pa_cl_vport_xscale, 6);
    LatteSetRegisters(0xA303, &reg->pa_cl_gb_vert_clip_adj, 4);
    LatteSetRegisters(0xA0B4, &reg->pa_sc_vport_zmin, 2);
}
void GX2SetViewport(float x, float y, float width, float height, float nearZ, float farZ) {
    GX2ViewportReg reg;
    GX2InitViewportReg(&reg, x, y, width, height, nearZ, farZ);
    GX2SetViewportReg(&reg);
}

void GX2SetCullOnlyControl(GX2FrontFace frontFace, BOOL cullFront, BOOL cullBack) {
    // The other two are always there on the console: a shape's value for all of it comes from its last vertex, and restarting works
    uint32_t v = (cullFront ? 1 : 0) | (cullBack ? 1 << 1 : 0) | (frontFace & 1) << 2 | 1 << 19 | 1 << 21;
    LatteSetRegisters(0xA205, &v, 1);
}
void GX2InitPolygonControlReg(GX2PolygonControlReg *reg, GX2FrontFace frontFace, BOOL cullFront, BOOL cullBack, BOOL polyMode,
        GX2PolygonMode polyModeFront, GX2PolygonMode polyModeBack, BOOL offsetFront, BOOL offsetBack, BOOL offsetPara) {
    reg->pa_su_sc_mode_cntl = (cullFront ? 1 : 0) | (cullBack ? 1 << 1 : 0) | (frontFace & 1) << 2 | (polyMode ? 1 << 3 : 0) | (polyModeFront & 7) << 5 |
        (polyModeBack & 7) << 8 | (offsetFront ? 1 << 11 : 0) | (offsetBack ? 1 << 12 : 0) | (offsetPara ? 1 << 13 : 0) | 1 << 19 | 1 << 21;
}
void GX2GetPolygonControlReg(GX2PolygonControlReg *reg, GX2FrontFace *frontFace, BOOL *cullFront, BOOL *cullBack, BOOL *polyMode,
        GX2PolygonMode *polyModeFront, GX2PolygonMode *polyModeBack, BOOL *offsetFront, BOOL *offsetBack, BOOL *offsetPara) {
    uint32_t v = reg->pa_su_sc_mode_cntl;
    *frontFace = GX2FrontFace(field(v, 2, 1));
    *cullFront = field(v, 0, 1); *cullBack = field(v, 1, 1);
    *polyMode = field(v, 3, 2);
    *polyModeFront = GX2PolygonMode(field(v, 5, 3)); *polyModeBack = GX2PolygonMode(field(v, 8, 3));
    *offsetFront = field(v, 11, 1); *offsetBack = field(v, 12, 1); *offsetPara = field(v, 13, 1);
}
void GX2SetPolygonControlReg(const GX2PolygonControlReg *reg) { LatteSetRegisters(0xA205, &reg->pa_su_sc_mode_cntl, 1); }
void GX2SetPolygonControl(GX2FrontFace frontFace, BOOL cullFront, BOOL cullBack, BOOL polyMode, GX2PolygonMode polyModeFront,
        GX2PolygonMode polyModeBack, BOOL offsetFront, BOOL offsetBack, BOOL offsetPara) {
    GX2PolygonControlReg reg;
    GX2InitPolygonControlReg(&reg, frontFace, cullFront, cullBack, polyMode, polyModeFront, polyModeBack, offsetFront, offsetBack, offsetPara);
    GX2SetPolygonControlReg(&reg);
}

void GX2InitPolygonOffsetReg(GX2PolygonOffsetReg *reg, float frontOffset, float frontScale, float backOffset, float backScale, float clamp) {
    // Slopes are for 1/16 of a pixel
    reg->pa_su_poly_offset_front_scale = bits(frontScale * 16.0f); reg->pa_su_poly_offset_front_offset = bits(frontOffset);
    reg->pa_su_poly_offset_back_scale = bits(backScale * 16.0f); reg->pa_su_poly_offset_back_offset = bits(backOffset);
    reg->pa_su_poly_offset_clamp = bits(clamp);
}
void GX2GetPolygonOffsetReg(GX2PolygonOffsetReg *reg, float *frontOffset, float *frontScale, float *backOffset, float *backScale, float *clamp) {
    *frontScale = number(reg->pa_su_poly_offset_front_scale) / 16.0f; *frontOffset = number(reg->pa_su_poly_offset_front_offset);
    *backScale = number(reg->pa_su_poly_offset_back_scale) / 16.0f; *backOffset = number(reg->pa_su_poly_offset_back_offset);
    *clamp = number(reg->pa_su_poly_offset_clamp);
}
void GX2SetPolygonOffsetReg(const GX2PolygonOffsetReg *reg) {
    LatteSetRegisters(0xA380, &reg->pa_su_poly_offset_front_scale, 4);
    LatteSetRegisters(0xA37F, &reg->pa_su_poly_offset_clamp, 1);
}
void GX2SetPolygonOffset(float frontOffset, float frontScale, float backOffset, float backScale, float clamp) {
    GX2PolygonOffsetReg reg;
    GX2InitPolygonOffsetReg(&reg, frontOffset, frontScale, backOffset, backScale, clamp);
    GX2SetPolygonOffsetReg(&reg);
}

void GX2InitPointLimitsReg(GX2PointLimitsReg *reg, float min, float max) { reg->pa_su_point_minmax = eighths(min) | eighths(max) << 16; }
void GX2GetPointLimitsReg(GX2PointLimitsReg *reg, float *min, float *max) {
    // Without the eighths
    *min = field(reg->pa_su_point_minmax, 0, 16) / 8;
    *max = field(reg->pa_su_point_minmax, 16, 16) / 8;
}
void GX2SetPointLimitsReg(const GX2PointLimitsReg *reg) { LatteSetRegisters(0xA281, &reg->pa_su_point_minmax, 1); }
void GX2SetPointLimits(float min, float max) {
    GX2PointLimitsReg reg;
    GX2InitPointLimitsReg(&reg, min, max);
    GX2SetPointLimitsReg(&reg);
}

void GX2InitAAMaskReg(GX2AAMaskReg *reg, uint8_t upperLeft, uint8_t upperRight, uint8_t lowerLeft, uint8_t lowerRight) {
    reg->pa_sc_aa_mask = upperLeft | upperRight << 8 | lowerLeft << 16 | uint32_t(lowerRight) << 24;
}
void GX2GetAAMaskReg(GX2AAMaskReg *reg, uint8_t *upperLeft, uint8_t *upperRight, uint8_t *lowerLeft, uint8_t *lowerRight) {
    uint32_t v = reg->pa_sc_aa_mask;
    *upperLeft = v; *upperRight = v >> 8; *lowerLeft = v >> 16; *lowerRight = v >> 24;
}
void GX2SetAAMaskReg(const GX2AAMaskReg *reg) { LatteSetRegisters(0xA312, &reg->pa_sc_aa_mask, 1); }
void GX2SetAAMask(uint8_t upperLeft, uint8_t upperRight, uint8_t lowerLeft, uint8_t lowerRight) {
    GX2AAMaskReg reg;
    GX2InitAAMaskReg(&reg, upperLeft, upperRight, lowerLeft, lowerRight);
    GX2SetAAMaskReg(&reg);
}

// What each mode adds to the alpha, with 2 bits for each of 2x2 pixels, and another that's set for all but the first
static const uint32_t DITHERS[5] = { 0xAA, 0x178, 0x1C6, 0x12D, 0x193 };
void GX2InitAlphaToMaskReg(GX2AlphaToMaskReg *reg, BOOL alphaToMask, GX2AlphaToMaskMode mode) {
    reg->db_alpha_to_mask = (alphaToMask ? 1 : 0) | (uint32_t(mode) < 5 ? DITHERS[mode] << 8 : 0);
}
void GX2GetAlphaToMaskReg(const GX2AlphaToMaskReg *reg, BOOL *alphaToMask, GX2AlphaToMaskMode *mode) {
    *alphaToMask = field(reg->db_alpha_to_mask, 0, 1);
    *mode = GX2_ALPHA_TO_MASK_MODE_NON_DITHERED;
    for (int i = 0; i < 5; i++) if (field(reg->db_alpha_to_mask, 8, 9) == DITHERS[i]) *mode = GX2AlphaToMaskMode(i);
}
void GX2SetAlphaToMaskReg(const GX2AlphaToMaskReg *reg) { LatteSetRegisters(0xA351, &reg->db_alpha_to_mask, 1); }
void GX2SetAlphaToMask(BOOL alphaToMask, GX2AlphaToMaskMode mode) {
    GX2AlphaToMaskReg reg;
    GX2InitAlphaToMaskReg(&reg, alphaToMask, mode);
    GX2SetAlphaToMaskReg(&reg);
}

void GX2SetRasterizerClipControl(BOOL rasterizer, BOOL zclipEnable) { GX2SetRasterizerClipControlHalfZ(rasterizer, zclipEnable, FALSE); }
void GX2SetRasterizerClipControlEx(BOOL rasterizer, BOOL zclipEnable, BOOL halfZ) { GX2SetRasterizerClipControlHalfZ(rasterizer, zclipEnable, halfZ); }
void GX2SetRasterizerClipControlHalfZ(BOOL rasterizer, BOOL zclipEnable, BOOL halfZ) {
    // Only the lowest bit of the first is used: the console draws nothing with 2
    uint32_t v = (halfZ ? 1 << 19 : 0) | (~rasterizer & 1) << 22 | 1 << 24 | (zclipEnable ? 0 : 3 << 26);
    LatteSetRegisters(0xA204, &v, 1);
}
void GX2SetPrimitiveRestartIndex(uint32_t index) { LatteSetRegisters(0xA103, &index, 1); }

// What GX2 sets for its own clears, copies and expansions, as a console's lists have it. Others do nothing. Not in wut's headers
void GX2SetSpecialState(uint32_t number, BOOL enable) {
    static const struct { uint8_t number; uint16_t reg; uint32_t on, off; } all[] = {
        { 0, 0xA206, 0x300, 0x43F }, { 0, 0xA204, 0x90000, 0x1000000 }, { 1, 0xA343, 3, 0 }, { 3, 0xA202, 0xCC0060, 0xCC0000 },
        { 4, 0xA343, 0x860, 0 }, { 4, 0xA344, 0x4000200, 0 }, { 5, 0xA293, 0x14000, 0x14001 }, { 5, 0xA343, 0x80C, 0 },
        { 5, 0xA344, 0x2A, 0 }, { 6, 0xA293, 0x34001, 0x14001 }, { 6, 0xA343, 0x88C, 0 }, { 6, 0xA344, 0x2A, 0 },
        { 7, 0xA202, 0xCC0070, 0xCC0000 }, { 8, 0xA344, 0x10000, 0 } };
    for (auto &one : all) if (one.number == number) LatteSetRegisters(one.reg, enable ? &one.on : &one.off, 1);
}
struct HiStencil { struct { uint32_t function; uint8_t first, second, unknown[2]; uint32_t enabled; } parts[2]; uint32_t regs[2]; }; // From Cemu's source
void GX2InitHiStencilInfoRegs(HiStencil *info) {
    for (int k = 0; k < 2; k++) {
        const auto &part = info->parts[k];
        info->regs[k] = (part.function & 7) | part.first << 4 | part.second << 12 | (part.enabled ? 1 : 0) << 24;
    }
}
void GX2SetHiStencilInfo(const HiStencil *info) { LatteSetRegisters(0xA34A, info->regs, 2); }
int32_t GX2GetMiscParam(uint32_t number) { // As a console gave them. What they mean isn't known, and nothing here would use them
    static const int32_t values[4] = { 0, 2, 1000, 3 };
    return number < 4 ? values[number] : -1;
}

static void defaultState() {
    // Of what's simulated, this is what the function sends on the console, as its own lists tell
    const GX2CompareFunction always = GX2_COMPARE_FUNC_ALWAYS;
    const GX2StencilFunction replace = GX2_STENCIL_FUNCTION_REPLACE;
    const GX2ChannelMask all = GX2_CHANNEL_MASK_RGBA;
    const GX2BlendMode src = GX2_BLEND_MODE_SRC_ALPHA, dst = GX2_BLEND_MODE_INV_SRC_ALPHA;
    const GX2BlendCombineMode add = GX2_BLEND_COMBINE_MODE_ADD;
    GX2SetDepthStencilControl(TRUE, TRUE, GX2_COMPARE_FUNC_LESS, FALSE, FALSE, always, replace, replace, replace, always, replace, replace, replace);
    GX2SetPolygonControl(GX2_FRONT_FACE_CCW, FALSE, FALSE, FALSE, GX2_POLYGON_MODE_TRIANGLE, GX2_POLYGON_MODE_TRIANGLE, FALSE, FALSE, FALSE);
    GX2SetPolygonOffset(0.0f, 0.0f, 0.0f, 0.0f, 0.0f);
    GX2SetPointLimits(1.0f, 1.0f);
    GX2SetAlphaToMask(FALSE, GX2_ALPHA_TO_MASK_MODE_NON_DITHERED);
    GX2SetPrimitiveRestartIndex(0xFFFFFFFF);
    GX2SetStencilMask(0xFF, 0xFF, 1, 0xFF, 0xFF, 1);
    GX2SetLineWidth(1.0f);
    GX2SetAlphaTest(FALSE, GX2_COMPARE_FUNC_LESS, 0.0f);
    GX2SetTargetChannelMasks(all, all, all, all, all, all, all, all);
    GX2SetColorControl(GX2_LOGIC_OP_COPY, 0, FALSE, TRUE);
    for (int i = 0; i < 8; i++) GX2SetBlendControl(GX2RenderTarget(i), src, dst, add, TRUE, src, dst, add);
    GX2SetBlendConstantColor(0.0f, 0.0f, 0.0f, 0.0f);
    GX2SetPointSize(1.0f, 1.0f);
    GX2SetRasterizerClipControlHalfZ(TRUE, TRUE, FALSE);
}
void GX2SetDefaultState() { defaultState(); }
void GX2SetupContextStateEx(GX2ContextState *state, BOOL) {
    LatteSetupContext(state);
    defaultState();
    GX2SetAAMask(0xFF, 0xFF, 0xFF, 0xFF); // Just new contexts have this one
    // What sets it again. The console's list loads the registers from its memory; this one only says to set the context
    LatteBeginList(state->shadowDisplayList, sizeof(state->shadowDisplayList));
    GX2SetContextState(state);
    state->shadowDisplayListSize = LatteEndList();
}
void GX2GetContextStateDisplayList(const GX2ContextState *state, void *outDisplayList, uint32_t *outSize) {
    // Where the list is, as Cemu's source has it, and not a copy as wut's header seems to say
    *(const void**)outDisplayList = state->shadowDisplayList;
    *outSize = state->shadowDisplayListSize;
}

// ---------------------------------------------------------------------------------------------------------------------
// Display lists: what's in them is the host's, see keep in latte.cpp. The console has one for each core, and here there's one in all

static struct { void *start; uint32_t size; } writing;
void GX2BeginDisplayListEx(void *displayList, uint32_t bytes, BOOL) {
    writing = { displayList, bytes };
    LatteBeginList(displayList, bytes);
}
uint32_t GX2EndDisplayList(void*) {
    writing = {};
    return LatteEndList();
}
BOOL GX2GetDisplayListWriteStatus() { return writing.start != nullptr; }
BOOL GX2GetCurrentDisplayList(void **outDisplayList, uint32_t *outSize) {
    if (!writing.start) return FALSE;
    if (outDisplayList) *outDisplayList = writing.start;
    if (outSize) *outSize = writing.size;
    return TRUE;
}
void GX2CallDisplayList(const void *displayList, uint32_t bytes) { LatteCallList(displayList, bytes); }
// On the console this goes before what wasn't flushed yet; here nothing ever waits
void GX2DirectCallDisplayList(const void *displayList, uint32_t bytes) { LatteCallList(displayList, bytes); }
void GX2CopyDisplayList(const void *displayList, uint32_t bytes) { LatteCopyList(displayList, bytes); }

void GX2RBeginDisplayListEx(GX2RBuffer *displayList, uint32_t, GX2RResourceFlags) {
    GX2BeginDisplayListEx(displayList->buffer, displayList->elemSize * displayList->elemCount, TRUE);
}
uint32_t GX2REndDisplayList(GX2RBuffer *displayList) { return GX2EndDisplayList(displayList->buffer); }
void GX2RCallDisplayList(GX2RBuffer *displayList, uint32_t size) { GX2CallDisplayList(displayList->buffer, size); }
void GX2RDirectCallDisplayList(GX2RBuffer *displayList, uint32_t size) { GX2DirectCallDisplayList(displayList->buffer, size); }

// ---------------------------------------------------------------------------------------------------------------------
// Samplers, as the registers they go in

static void put(uint32_t &reg, int first, int count, uint32_t value) {
    const uint32_t mask = ((1u << count) - 1) << first;
    reg = (reg & ~mask) | (value << first & mask);
}
void GX2InitSampler(GX2Sampler *sampler, GX2TexClampMode clampMode, GX2TexXYFilterMode filter) {
    sampler->regs[0] = 1 << 15 | 1 << 17 | 1 << 25; // The nearest slice and mipmap
    sampler->regs[1] = 0x3FF << 10; // Any mipmap
    sampler->regs[2] = 1u << 31;
    GX2InitSamplerClamping(sampler, clampMode, clampMode, clampMode);
    put(sampler->regs[0], 9, 3, filter);
    put(sampler->regs[0], 12, 3, filter);
}
void GX2InitSamplerClamping(GX2Sampler *sampler, GX2TexClampMode x, GX2TexClampMode y, GX2TexClampMode z) {
    put(sampler->regs[0], 0, 3, x);
    put(sampler->regs[0], 3, 3, y);
    put(sampler->regs[0], 6, 3, z);
}
// Anisotropic filters have numbers from 4 on, as Cemu's source has it
void GX2InitSamplerXYFilter(GX2Sampler *sampler, GX2TexXYFilterMode mag, GX2TexXYFilterMode min, GX2TexAnisoRatio ratio) {
    put(sampler->regs[0], 9, 3, mag | (ratio ? 4 : 0));
    put(sampler->regs[0], 12, 3, min | (ratio ? 4 : 0));
    put(sampler->regs[0], 19, 3, ratio);
}
void GX2InitSamplerZMFilter(GX2Sampler *sampler, GX2TexZFilterMode z, GX2TexMipFilterMode mip) {
    put(sampler->regs[0], 15, 2, z);
    put(sampler->regs[0], 17, 2, mip);
}
void GX2InitSamplerLOD(GX2Sampler *sampler, float min, float max, float bias) {
    // In 1/64 of a level, cut toward 0. What's outside of the register's bits is lost: fits all of the console's 400 samplers
    put(sampler->regs[1], 0, 10, uint32_t(int32_t(min * 64)));
    put(sampler->regs[1], 10, 10, uint32_t(int32_t(max * 64)));
    put(sampler->regs[1], 20, 12, uint32_t(int32_t(bias * 64)));
}
void GX2InitSamplerLODAdjust(GX2Sampler *sampler, float bias, BOOL minorAxis) {
    // In 1/32, the same way
    put(sampler->regs[2], 20, 6, uint32_t(int32_t(bias * 32)));
    put(sampler->regs[0], 31, 1, minorAxis ? 1 : 0);
}
void GX2InitSamplerFilterAdjust(GX2Sampler *sampler, BOOL highPrecision, GX2TexMipPerfMode mip, GX2TexZPerfMode z) {
    put(sampler->regs[2], 14, 1, highPrecision ? 1 : 0);
    put(sampler->regs[2], 15, 3, mip);
    put(sampler->regs[2], 18, 2, z);
}
void GX2InitSamplerBorderType(GX2Sampler *sampler, GX2TexBorderType borderType) { put(sampler->regs[0], 22, 2, borderType); }
// Not in wut's headers. The registers are where Cemu's source has them
static void setBorder(uint32_t first, uint32_t unit, float red, float green, float blue, float alpha) {
    const float color[4] = { red, green, blue, alpha };
    LatteSetRegisters(first + unit * 4, (const uint32_t*)color, 4);
}
void GX2SetPixelSamplerBorderColor(uint32_t unit, float red, float green, float blue, float alpha) { setBorder(0x2900, unit, red, green, blue, alpha); }
void GX2SetVertexSamplerBorderColor(uint32_t unit, float red, float green, float blue, float alpha) { setBorder(0x2980, unit, red, green, blue, alpha); }
void GX2SetGeometrySamplerBorderColor(uint32_t unit, float red, float green, float blue, float alpha) { setBorder(0x2A00, unit, red, green, blue, alpha); }
// Compute shaders run as if they were for vertices, so what's set for one is there for the other, as Cemu's source has it. Not in
// wut's headers either
void GX2SetComputeSamplerBorderColor(uint32_t unit, float red, float green, float blue, float alpha) { setBorder(0x2980, unit, red, green, blue, alpha); }
void GX2SetComputeSampler(const GX2Sampler *sampler, uint32_t unit) { GX2SetVertexSampler(sampler, unit); }
void GX2SetComputeTexture(const GX2Texture *texture, uint32_t unit) { GX2SetVertexTexture(texture, unit); }
void GX2SetComputeUniformBlock(uint32_t location, uint32_t size, const void *data) { GX2SetVertexUniformBlock(location, size, data); }
void GX2InitSamplerDepthCompare(GX2Sampler *sampler, GX2CompareFunction depthCompare) { put(sampler->regs[0], 26, 3, depthCompare); }
void GX2InitSamplerRoundingMode(GX2Sampler *sampler, GX2RoundingMode roundingMode) { put(sampler->regs[2], 28, 1, roundingMode); }

// ---------------------------------------------------------------------------------------------------------------------
// Surfaces

uint32_t GX2GetSurfaceSwizzle(const GX2Surface *surface) { return field(surface->swizzle, 8, 8); }
void GX2SetSurfaceSwizzle(GX2Surface *surface, uint32_t swizzle) { surface->swizzle = (surface->swizzle & ~0xFF00) | swizzle << 8; }
// What queries wrote, once all of it is there: little-endian pairs of samples before and after, or primitives that would be written and
// that were, before and then after. Each has its highest bit when it's done
BOOL GX2QueryGetOcclusionResult(const void *data, uint64_t *result) {
    uint64_t v[8], sum = 0;
    memcpy(v, data, sizeof(v));
    for (uint64_t &value : v) value = __builtin_bswap64(value);
    for (int i = 0; i < 8; i += 2) {
        if ((v[i] ^ v[i + 1]) >> 63) return FALSE;
        sum += v[i + 1] - v[i];
    }
    *result = sum;
    return TRUE;
}
BOOL GX2QueryGetStreamOutStatsResult(const void *data, uint64_t *result) {
    uint32_t v[8];
    memcpy(v, data, sizeof(v));
    for (int i = 0; i < 8; i += 2) if (!(v[i] >> 31)) return FALSE;
    result[0] = v[7] - v[3];
    result[1] = v[5] - v[1];
    return TRUE;
}

// Memory always has all of the colors and depths here, as it does on the console after these
void GX2ExpandDepthBuffer(GX2DepthBuffer*) {}

uint32_t GX2GetSurfaceFormatBits(uint32_t format) { // A pixel's, also of compressed ones
    static const uint8_t sizes[0x40] = { 0, 8, 8, 0, 0, 16, 16, 16, 16, 0, 16, 16, 16, 32, 32, 32, 32, 32, 0, 32, 0, 0, 32, 0, 0, 32, 32, 32,
        64, 64, 64, 64, 64, 0, 128, 128, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 4, 8, 8, 4, 8 };
    return sizes[format & 0x3F];
}
BOOL GX2SurfaceIsCompressed(uint32_t format) { return (format & 0x3F) >= 0x31 && (format & 0x3F) <= 0x35; }
uint32_t GX2GetAttribFormatBits(uint32_t format) {
    static const uint8_t sizes[0x20] = { 8, 8, 16, 16, 16, 32, 32, 32, 32, 32, 32, 32, 64, 64, 64, 64, 96, 96, 128, 128 };
    return sizes[format & 0x1F];
}

void GX2CalcDepthBufferHiZInfo(GX2DepthBuffer *depthBuffer, uint32_t *outSize, uint32_t *outAlignment) {
    // A word for each 8x8 pixels, which fits all 96 sizes the console gave. Nothing here uses it
    const uint32_t height = (depthBuffer->surface.height + 255) & ~255, pitch = (depthBuffer->surface.pitch + 255) & ~255;
    *outSize = pitch * height / 64 * 4;
    *outAlignment = 0x200;
}
// How levels are kept. Not in wut's headers, but its library has them
uint32_t GX2GetSurfaceMipPitch(const GX2Surface *surface, uint32_t level) {
    uint32_t place[2];
    LatteMipPlace(surface, level, place);
    return place[0];
}
uint32_t GX2GetSurfaceMipSliceSize(const GX2Surface *surface, uint32_t level) {
    uint32_t place[2];
    LatteMipPlace(surface, level, place);
    return place[1];
}
uint32_t GX2GetSurfaceSwizzleOffset(const GX2Surface *surface, uint32_t level) {
    // Only levels with large tiles have one
    return surface->tileMode < 4 || surface->tileMode > 15 || level >= field(surface->swizzle, 16, 8) ? 0 : surface->swizzle & 0xFFFF;
}
void GX2InitDepthBufferHiZEnable(GX2DepthBuffer *depthBuffer, BOOL enable) { put(depthBuffer->regs[2], 25, 1, enable ? 1 : 0); }

// ---------------------------------------------------------------------------------------------------------------------
// Clears

void GX2SetClearDepth(GX2DepthBuffer *buffer, float depth) {
    buffer->depthClear = depth;
    uint32_t v = bits(depth);
    LatteSetRegisters(0xA00B, &v, 1);
}
void GX2SetClearStencil(GX2DepthBuffer *buffer, uint8_t stencil) {
    buffer->stencilClear = stencil;
    uint32_t v = stencil;
    LatteSetRegisters(0xA00A, &v, 1);
}
void GX2SetClearDepthStencil(GX2DepthBuffer *buffer, float depth, uint8_t stencil) {
    GX2SetClearDepth(buffer, depth);
    GX2SetClearStencil(buffer, stencil);
}
void GX2ClearBuffersEx(GX2ColorBuffer *color, GX2DepthBuffer *depth, float red, float green, float blue, float alpha, float z,
        uint8_t stencil, GX2ClearFlags mode) {
    GX2ClearColor(color, red, green, blue, alpha);
    GX2ClearDepthStencilEx(depth, z, stencil, mode);
}

// ---------------------------------------------------------------------------------------------------------------------
// Shaders

uint32_t GX2GetVertexShaderGPRs(const GX2VertexShader *shader) { return field(shader->regs.sq_pgm_resources_vs, 0, 8); }
uint32_t GX2GetVertexShaderStackEntries(const GX2VertexShader *shader) { return field(shader->regs.sq_pgm_resources_vs, 8, 8); }
uint32_t GX2GetPixelShaderGPRs(const GX2PixelShader *shader) { return field(shader->regs.sq_pgm_resources_ps, 0, 8); }
uint32_t GX2GetPixelShaderStackEntries(const GX2PixelShader *shader) { return field(shader->regs.sq_pgm_resources_ps, 8, 8); }
uint32_t GX2GetGeometryShaderGPRs(const GX2GeometryShader *shader) { return field(shader->regs.sq_pgm_resources_gs, 0, 8); }
uint32_t GX2GetGeometryShaderStackEntries(const GX2GeometryShader *shader) { return field(shader->regs.sq_pgm_resources_gs, 8, 8); }

// Geometry shaders and stream out. The sizes are the ones both Cemu's and decaf's sources have
uint32_t GX2CalcGeometryShaderInputRingBufferSize(uint32_t ringItemSize) { return ringItemSize * 4 * 0x1000; }
uint32_t GX2CalcGeometryShaderOutputRingBufferSize(uint32_t ringItemSize) { return ringItemSize * 4 * 0x1000; }
void GX2RSetGeometryUniformBlock(GX2RBuffer *buffer, uint32_t location, uint32_t offset) {
    GX2SetGeometryUniformBlock(location, buffer->elemSize * buffer->elemCount - offset, (uint8_t*)buffer->buffer + offset);
}
// As the others of GX2R, which draws with them on the console confirm. They aren't in wut's headers, and what follows neither
void GX2RSetGeometryShaderInputRingBuffer(GX2RBuffer *buffer) { GX2SetGeometryShaderInputRingBuffer(buffer->buffer, buffer->elemSize * buffer->elemCount); }
void GX2RSetGeometryShaderOutputRingBuffer(GX2RBuffer *buffer) { GX2SetGeometryShaderOutputRingBuffer(buffer->buffer, buffer->elemSize * buffer->elemCount); }
void GX2SetStreamOutBuffer(uint32_t number, const void *buffer);
void GX2RSetStreamOutBuffer(uint32_t number, const void *buffer) { GX2SetStreamOutBuffer(number, buffer); }
// Tessellation's own registers, from AMD's R6xx register guide (x.org). What else GX2 sets for it isn't known, so draws with it stop
void GX2SetTessellation(GX2TessellationMode mode, GX2PrimitiveMode, GX2IndexType) {
    const uint32_t v = mode;
    LatteSetRegisters(0xA285, &v, 1);
}
void GX2SetMaxTessellationLevel(float level) { const uint32_t v = bits(level); LatteSetRegisters(0xA286, &v, 1); }
void GX2SetMinTessellationLevel(float level) { const uint32_t v = bits(level); LatteSetRegisters(0xA287, &v, 1); }
void GX2SetStreamOutEnable(BOOL enable) {
    const uint32_t v = enable ? 1 : 0;
    LatteSetRegisters(0xA2AC, &v, 1);
}
void GX2RSetVertexUniformBlock(GX2RBuffer *buffer, uint32_t location, uint32_t offset) {
    GX2SetVertexUniformBlock(location, buffer->elemSize * buffer->elemCount - offset, (uint8_t*)buffer->buffer + offset);
}
void GX2RSetPixelUniformBlock(GX2RBuffer *buffer, uint32_t location, uint32_t offset) {
    GX2SetPixelUniformBlock(location, buffer->elemSize * buffer->elemCount - offset, (uint8_t*)buffer->buffer + offset);
}

// Code that reads each of a vertex's values from its buffer, as Cemu's GX2 writes it: groups of up to 16, a return, then what to read
// For tessellation each value is read from as many vertices as a patch has, between two groups of instructions that copy where in the
// patch the vertex is and its vertices' numbers. As the console writes it, for what was asked
static uint32_t fetchFlow(uint32_t attributes) { return (((attributes + 15) / 16 + 1) * 8 + 15) & ~15; }
static uint32_t patchVertices(GX2FetchShaderType type) { return type == GX2_FETCH_SHADER_TESSELLATION_LINE ? 2 : type == GX2_FETCH_SHADER_TESSELLATION_TRIANGLE ? 3 : 4; }
// How long the instructions before the values are, which for a level for each side also work out the numbers of the patch's vertices
static uint32_t patchCode(GX2FetchShaderType type, GX2TessellationMode mode) {
    return mode != GX2_TESSELLATION_MODE_ADAPTIVE ? 4 : type == GX2_FETCH_SHADER_TESSELLATION_LINE ? 11 : type == GX2_FETCH_SHADER_TESSELLATION_TRIANGLE ? 57 : 43;
}
uint32_t GX2CalcFetchShaderSizeEx(uint32_t attributes, GX2FetchShaderType type, GX2TessellationMode mode) {
    if (type == GX2_FETCH_SHADER_TESSELLATION_NONE) return fetchFlow(attributes) + attributes * 16;
    if (attributes < 2) LatteStop("fetch shaders for tessellation are only known with two attributes for the patch");
    const uint32_t values = (attributes - 2) * patchVertices(type); // GX2 always takes two to be the patch's own
    return (((values + 15) / 16 + 7 + patchCode(type, mode)) * 8 + 15 & ~15) + values * 16;
}
static void putWord(uint8_t *at, uint32_t word) { word = __builtin_bswap32(word); memcpy(at, &word, 4); } // The GPU's order
static void putFetch(uint8_t *at, const GX2AttribStream &s, uint32_t from, uint32_t location) {
    // One value, from the vertex whose number is in one of the first two registers
    static const uint8_t formats[20] = { 0x01, 0x02, 0x05, 0x06, 0x07, 0x0D, 0x0E, 0x0F, 0x10, 0x16, 0x1A, 0x19, 0x1D, 0x1E, 0x1F, 0x20, 0x2F, 0x30, 0x22, 0x23 };
    static const uint8_t sizes[20] = { 1, 1, 2, 2, 2, 4, 4, 4, 4, 4, 4, 4, 8, 8, 8, 8, 12, 12, 16, 16 }; // In bytes
    static const uint8_t swaps[20] = { 0, 0, 1, 1, 0, 2, 2, 1, 1, 2, 0, 2, 2, 2, 1, 1, 2, 2, 2, 2 }; // By 2 or 4 bytes, unless it's told how
    const uint32_t format = s.format & 0x3F;
    if (format >= 20) LatteStop("unknown attribute format");
    const uint32_t kind = s.format & GX2_ATTRIB_FLAG_SCALED ? 2 : s.format & GX2_ATTRIB_FLAG_INTEGER ? 1 : 0;
    uint32_t order = 0;
    for (int k = 0; k < 4; k++) order |= ((s.mask >> (24 - k * 8)) & 7) << (k * 3);
    putWord(at, 1 | s.type << 5 | (s.buffer + 0xA0) << 8 | (from >> 2) << 16 | (from & 3) << 24 | uint32_t(sizes[format] - 1) << 26);
    putWord(at + 4, (location & 0xFF) | order << 9 | formats[format] << 22 | kind << 28 | (s.format & GX2_ATTRIB_FLAG_SIGNED ? 1 << 30 : 0));
    putWord(at + 8, (s.offset & 0xFFFF) | (s.endianSwap == GX2_ENDIAN_SWAP_DEFAULT ? swaps[format] : s.endianSwap) << 16 | 1 << 19);
}
static void initPatchFetch(GX2FetchShader *shader, uint8_t *program, uint32_t count, const GX2AttribStream *streams, GX2FetchShaderType type,
        GX2TessellationMode mode) {
    const uint32_t vertices = patchVertices(type), size = GX2CalcFetchShaderSizeEx(count, type, mode);
    const uint32_t values = (count - 2) * vertices, groups = (values + 15) / 16;
    *shader = {};
    shader->type = type;
    const bool adaptive = mode == GX2_TESSELLATION_MODE_ADAPTIVE;
    const uint32_t registers = !adaptive ? 2 : type == GX2_FETCH_SHADER_TESSELLATION_LINE ? 3 : 7; // The vertex shader's come after them
    shader->regs.sq_pgm_resources_fs = registers;
    shader->size = size;
    shader->program = program;
    shader->attribCount = count;
    memset(program, 0, size);
    // The first instructions, what to read in groups of up to 16, the others, and a return
    const uint32_t before = groups + 3, code = patchCode(type, mode), after = before + code, first = (after + 4) * 8 + 15 & ~15;
    uint32_t flow = 0;
    auto control = [&](uint32_t low, uint32_t high) { putWord(program + flow, low); putWord(program + flow + 4, high); flow += 8; };
    control(before, 0x20000000 | (code - 1) << 18);
    for (uint32_t i = 0; i < groups; i++) {
        const uint32_t n = std::min<uint32_t>(values - i * 16, 16) - 1;
        control(first / 8 + i * 32, 0x81800000 | (n & 7) << 10 | (n & 8) << 16);
    }
    control(after, 0x200C0000);
    control(0, 0x8A000000);
    // Instructions, each with registers and channels it reads. The place goes to the register of that attribute, and the numbers always to
    // the vertex shader's first, wherever theirs is
    enum { X, Y, Z, W, ZERO = 0xF8, ONE = 0xF9, ONE_INT = 0xFA, LITERAL = 0xFD, NEGATED = 1 << 12 };
    enum { ADD = 0, MOV = 0x19, ADD_INT = 0x34, SUB_INT = 0x35, PRED_SETE_INT = 0x42 };
    auto R = [](uint32_t gpr, uint32_t channel) { return gpr | channel << 10; };
    uint32_t next = before;
    auto put = [&](uint32_t op, uint32_t gpr, uint32_t channel, uint32_t a, uint32_t b, bool last, uint32_t only = 0) {
        putWord(program + next * 8, a | b << 13 | only << 29 | uint32_t(last) << 31);
        putWord(program + next++ * 8 + 4, 0x10 | op << 7 | (op == PRED_SETE_INT) << 3 | gpr << 21 | channel << 29);
    };
    auto literals = [&](uint32_t gpr, uint32_t from) {
        for (uint32_t k = 0; k < 4; k++) put(MOV, gpr, k, R(LITERAL, k), ZERO, k == 3);
        for (uint32_t k = 0; k < 4; k++) putWord(program + next * 8 + k * 4, from + k);
        next += 2;
    };
    uint32_t to = registers;
    for (uint32_t i = 0; i < count; i++) if (streams[i].buffer == 16 && !streams[i].offset) to = registers + streams[i].location;
    if (adaptive && vertices == 2) {
        // The numbers are twice the patch's and one more, meant to be swapped in one half of it. But the instruction that should tell which one
        // does nothing, like the console has it, so they never are. They're negated as floats, which only sets their highest bit
        put(ADD_INT, 1, X, R(0, Z), R(0, Z), true);
        put(ADD_INT, 1, Y, R(1, X), ONE_INT, true);
        putWord(program + next * 8, R(0, Y) | ZERO << 13 | 1u << 31);
        putWord(program + next++ * 8 + 4, 64 << 21);
        for (uint32_t only = 3; only > 1; only--) for (uint32_t k = 0; k < 2; k++) put(MOV, 2, k, R(1, k ^ (only == 2)) | NEGATED, ZERO, k, only);
        for (uint32_t k = 0; k < 4; k++) put(MOV, to, k, k ? R(k == 3 ? ONE : ZERO, k) : R(0, X), ZERO, k == 3);
    }
    else if (adaptive) {
        // The numbers are the patch's times how many vertices it has and more, then put in the order that the hardware says
        const bool quad = vertices == 4;
        const uint32_t numbers = quad ? 3 : 2, small = quad ? 4 : 3, order = R(1, quad ? X : Y);
        if (quad) {
            for (uint32_t k = 0; k < 2; k++) put(MOV, 2, k, R(0, 1 + k), ZERO, k);
            for (uint32_t k = 0; k < 2; k++) put(ADD, 2, 2 + k, R(ONE, k), R(0, 1 + k) | NEGATED, k);
        }
        literals(small, 0);
        if (!quad) literals(4, 4);
        const uint32_t base = quad ? R(3, X) : R(2, W);
        put(ADD_INT, base & 127, base >> 10, quad ? R(0, X) : R(1, X), quad ? R(0, X) : R(1, X), true);
        put(ADD_INT, base & 127, base >> 10, base, quad ? base : R(1, X), true);
        for (uint32_t k = quad; k < vertices; k++) put(ADD_INT, numbers, k, base, R(small, k), k == vertices - 1);
        static const uint8_t triangles[6][3] = { { 0, 1, 2 }, { 2, 0, 1 }, { 1, 2, 0 }, { 1, 0, 2 }, { 0, 2, 1 }, { 2, 1, 0 } };
        for (uint32_t i = 0; i < (quad ? 4 : 6); i++) {
            const uint32_t k = i % vertices;
            if (!k) for (uint32_t n = 0; n < vertices; n++) put(SUB_INT, 5, n, R(small + (i > 2 && !quad), n), order, n == vertices - 1);
            put(PRED_SETE_INT, 1, W, R(5, k), R(small, X), true);
            for (uint32_t n = 0; n < 4; n++) put(MOV, 6, n, R(numbers, quad ? n ^ i : n == 3 ? 3 : triangles[i][n]), ZERO, n == 3, 3);
        }
        for (uint32_t k = 0; k < 4; k++) put(MOV, to, k, quad ? R(2, k) : k == 3 ? R(ONE, W) : R(0, 2 - k), ZERO, k == 3);
    }
    else {
        const uint32_t places[3][4] = { { R(0, X), R(ZERO, Y), R(ZERO, Z), R(ONE, W) }, { R(0, Z), R(0, Y), R(0, X), R(ONE, W) }, { R(0, X), R(0, Y), R(ZERO, Z), R(ONE, W) } };
        for (uint32_t k = 0; k < 4; k++) put(MOV, to, k, places[type - 1][k], ZERO, k == 3);
    }
    const uint32_t numbers[3][4] = { { R(0, Y), R(0, Z), R(0, Y), R(0, Y) }, { R(1, X), R(1, Y), R(1, Z), R(1, X) }, { R(0, Z), R(1, X), R(1, Y), R(1, Z) } };
    for (uint32_t k = 0; k < 4; k++) {
        const uint32_t from = !adaptive ? numbers[type - 1][k] : vertices == 2 ? R(2, k == 1) : R(6, vertices == 3 && k == 3 ? 0 : k);
        put(MOV, registers, k, from, ZERO, k == 3);
    }
    if (vertices == 2) program[(next - 1) * 8 + 4 + 2] |= 3 << 2; // The turn it reads in
    static const uint8_t numbered[] = { 1, 4, 2 }; // Which register and channel has the first vertex's number
    uint32_t at = first, instanced = 0;
    for (uint32_t i = 0; i < count; i++) {
        if (streams[i].buffer == 16) continue;
        if (at + vertices * 16 > size) break; // Without the patch's own two, the last ones are lost
        if (streams[i].type == GX2_ATTRIB_INDEX_PER_INSTANCE && streams[i].aluDivisor == 1) {
            // Read once, and what was left for the other vertices stays empty at the end
            putFetch(program + at, streams[i], 3, streams[i].location);
            at += 16;
            instanced++;
            continue;
        }
        if (instanced || streams[i].type != GX2_ATTRIB_INDEX_PER_VERTEX) LatteStop("fetch shaders for tessellation are only known with values for each vertex, then ones for each instance");
        for (uint32_t k = 0; k < vertices; k++, at += 16) {
            uint32_t from = adaptive ? (vertices == 2 ? 8 : 24) + k : numbered[type - 1] + k;
            if (type == GX2_FETCH_SHADER_TESSELLATION_QUAD && k && !adaptive) from++; // The first one's last is the instance
            putFetch(program + at, streams[i], from, streams[i].location + k);
        }
    }
}
void GX2InitFetchShaderEx(GX2FetchShader *shader, uint8_t *program, uint32_t count, const GX2AttribStream *streams, GX2FetchShaderType type,
        GX2TessellationMode mode) {
    if (type != GX2_FETCH_SHADER_TESSELLATION_NONE) return initPatchFetch(shader, program, count, streams, type, mode);
    *shader = {};
    shader->type = type;
    shader->size = GX2CalcFetchShaderSizeEx(count, type, mode);
    shader->program = program;
    shader->attribCount = count;
    memset(program, 0, shader->size);
    auto put = [&](uint32_t at, uint32_t word) { word = __builtin_bswap32(word); memcpy(program + at, &word, 4); }; // The GPU's order
    const uint32_t flow = fetchFlow(count);
    uint32_t at = 0;
    for (uint32_t i = 0; i < count; i += 16, at += 8) {
        const uint32_t n = std::min<uint32_t>(count - i, 16) - 1;
        put(at, (flow + i * 16) / 8);
        put(at + 4, 0x03 << 23 | (n & 7) << 10 | (n & 8) << 16);
    }
    put(at + 4, 0x8A000000);
    for (uint32_t i = 0; i < count; i++) {
        const GX2AttribStream &s = streams[i];
        uint32_t from = 0; // The vertex, or the instance, or that over one of two divisors
        if (s.type == GX2_ATTRIB_INDEX_PER_INSTANCE) {
            if (s.aluDivisor == 1) from = 3;
            else {
                uint32_t k = 0;
                while (k < shader->numDivisors && shader->divisors[k] != s.aluDivisor) k++;
                if (k == 2) LatteStop("more than two divisors");
                if (k == shader->numDivisors) shader->divisors[shader->numDivisors++] = s.aluDivisor;
                from = 1 + k;
            }
        }
        putFetch(program + flow + i * 16, s, from, s.location);
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// GX2R, whose memory is just the heap's here, and never needs invalidating

static const uint32_t KEPT = ~uint32_t(GX2R_RESOURCE_LOCKED | GX2R_RESOURCE_GX2R_ALLOCATED); // The flags that stay as they're given

BOOL GX2RIsUserMemory(GX2RResourceFlags flags) { return !(flags & GX2R_RESOURCE_GX2R_ALLOCATED); }
BOOL GX2RBufferExists(GX2RBuffer *buffer) { return buffer && buffer->buffer; }
uint32_t GX2RGetBufferAlignment(GX2RResourceFlags flags) {
    const uint32_t large = GX2R_RESOURCE_BIND_STREAM_OUTPUT | GX2R_RESOURCE_BIND_UNIFORM_BLOCK | GX2R_RESOURCE_BIND_SHADER_PROGRAM |
        GX2R_RESOURCE_BIND_GS_RING_BUFFER;
    return flags & large ? 0x100 : 0x40;
}
uint32_t GX2RGetBufferAllocationSize(GX2RBuffer *buffer) { return (buffer->elemSize * buffer->elemCount + 0x3F) & ~0x3F; }
BOOL GX2RCreateBuffer(GX2RBuffer *buffer) {
    buffer->buffer = memalign(GX2RGetBufferAlignment(buffer->flags), GX2RGetBufferAllocationSize(buffer));
    buffer->flags = GX2RResourceFlags((buffer->flags & KEPT) | GX2R_RESOURCE_GX2R_ALLOCATED);
    return buffer->buffer != nullptr;
}
BOOL GX2RCreateBufferUserMemory(GX2RBuffer *buffer, void *memory, uint32_t) {
    buffer->buffer = memory;
    buffer->flags = GX2RResourceFlags(buffer->flags & KEPT);
    return TRUE;
}
void GX2RDestroyBufferEx(GX2RBuffer *buffer, GX2RResourceFlags) {
    if (!GX2RIsUserMemory(buffer->flags)) free(buffer->buffer);
    buffer->buffer = nullptr;
}
void *GX2RLockBufferEx(GX2RBuffer *buffer, GX2RResourceFlags) { return buffer->buffer; }
void GX2RUnlockBufferEx(GX2RBuffer*, GX2RResourceFlags) {}
void GX2RInvalidateBuffer(GX2RBuffer*, GX2RResourceFlags) {}
void GX2RInvalidateMemory(GX2RResourceFlags, void*, uint32_t) {}

// Surfaces of its own aren't there, since nothing needs them
BOOL GX2RCreateSurface(GX2Surface*, GX2RResourceFlags) { return FALSE; }
BOOL GX2RCreateSurfaceUserMemory(GX2Surface *surface, uint8_t *image, uint8_t *mipmap, GX2RResourceFlags flags) {
    surface->resourceFlags = GX2RResourceFlags(flags & KEPT);
    GX2CalcSurfaceSizeAndAlignment(surface);
    surface->image = image;
    surface->mipmaps = mipmap;
    return TRUE;
}
BOOL GX2RDestroySurfaceEx(GX2Surface *surface, GX2RResourceFlags) { surface->image = nullptr; return TRUE; }
BOOL GX2RInvalidateSurface(GX2Surface*, int32_t, GX2RResourceFlags) { return TRUE; }
void *GX2RLockSurfaceEx(GX2Surface *surface, int32_t, GX2RResourceFlags) { return surface->image; }
void GX2RUnlockSurfaceEx(GX2Surface*, int32_t, GX2RResourceFlags) {}

void GX2RSetAttributeBuffer(GX2RBuffer *buffer, uint32_t index, uint32_t stride, uint32_t offset) {
    GX2SetAttribBuffer(index, buffer->elemSize * buffer->elemCount - offset, stride, (uint8_t*)buffer->buffer + offset);
}
void GX2RDrawIndexed(GX2PrimitiveMode mode, GX2RBuffer *buffer, GX2IndexType type, uint32_t count, uint32_t indexOffset,
        uint32_t vertexOffset, uint32_t instances) {
    GX2DrawIndexedEx(mode, count, type, (uint8_t*)buffer->buffer + indexOffset * buffer->elemSize, vertexOffset, instances);
}

// ---------------------------------------------------------------------------------------------------------------------
// Tiling apertures. Tiled surfaces are kept as rows here, so an aperture is the surface itself, unless its bytes are swapped:
// then it's a copy, and what's written there only gets to the surface when it's freed. The same goes for surfaces of one byte a
// pixel, which the console's apertures mix up: every 8 pixels change places with the next 8, and every 2 rows with the next 2

static struct { GX2Surface surface; uint32_t swap; uint8_t *memory; bool mixed; } apertures[32];

static void copyAperture(int i, bool back) {
    const GX2Surface &s = apertures[i].surface;
    uint8_t *image = (uint8_t*)s.image, *memory = apertures[i].memory;
    for (uint32_t at = 0; at < s.imageSize; at++) {
        uint32_t other = apertures[i].mixed ? ((at / s.pitch) ^ 2) * s.pitch + ((at % s.pitch) ^ 8) : at ^ apertures[i].swap;
        (back ? image : memory)[at] = (back ? memory : image)[other];
    }
}
void GX2AllocateTilingApertureEx(GX2Surface *surface, uint32_t level, uint32_t depth, GX2EndianSwapMode endian, GX2ApertureHandle *handle,
        void **address) {
    if (level || depth || surface->aa) LatteStop("only the first picture of a surface with one sample has apertures");
    if (endian > GX2_ENDIAN_SWAP_8_IN_32) LatteStop("which bytes an aperture swaps by default isn't known");
    int i = 0;
    while (i < 32 && apertures[i].memory) i++;
    if (i == 32) LatteStop("more than 32 apertures");
    apertures[i].surface = *surface;
    apertures[i].swap = endian == GX2_ENDIAN_SWAP_8_IN_16 ? 1 : endian == GX2_ENDIAN_SWAP_8_IN_32 ? 3 : 0;
    apertures[i].mixed = (surface->format & 0x3F) == 0x01;
    // Small ones are tiled in another way, which wasn't looked at
    if (apertures[i].mixed && (apertures[i].swap || surface->width < 64 || surface->height < 32 || surface->imageSize % (surface->pitch * 4)))
        LatteStop("how an aperture mixes up a surface like this isn't known");
    const bool copied = apertures[i].swap || apertures[i].mixed;
    apertures[i].memory = (uint8_t*)(copied ? memalign(0x100, surface->imageSize) : surface->image);
    if (copied) copyAperture(i, false);
    *handle = i + 1;
    *address = apertures[i].memory;
}
void GX2FreeTilingAperture(GX2ApertureHandle handle) {
    int i = int(handle) - 1;
    if (i < 0 || i >= 32 || !apertures[i].memory) return;
    if (apertures[i].memory != apertures[i].surface.image) {
        copyAperture(i, true);
        free(apertures[i].memory);
    }
    apertures[i].memory = nullptr;
}

// ---------------------------------------------------------------------------------------------------------------------
// Refreshes and events. Refreshes come on the runtime's clock, if it runs, see guestClock in tests/jit/guest/runtime.cpp

extern bool guestClock;
extern uint64_t guestNow;
void latteWaitRefresh() { // The other threads do all they have to until then
    static const uint64_t REFRESH = 16683350;
    std::this_thread::sleep_for(std::chrono::nanoseconds(REFRESH - guestNow % REFRESH));
}

static struct { GX2EventCallbackFunction func; void *data; } callbacks[5];
static uint32_t swapInterval = 1;
static bool flipped; // Whether there was a flip that its callback wasn't told of

static void tellEvents() {
    // The console has a thread of its own for them too
    for (;;) {
        latteWaitRefresh();
        for (GX2EventType type : { GX2_EVENT_TYPE_VSYNC, GX2_EVENT_TYPE_FLIP }) {
            if (type == GX2_EVENT_TYPE_FLIP && !flipped) continue;
            if (type == GX2_EVENT_TYPE_FLIP) flipped = false;
            if (callbacks[type].func) callbacks[type].func(type, callbacks[type].data);
        }
    }
}
// Only refreshes and flips are ever told: nothing here interrupts the pipe, and there are no display lists to overrun
void GX2SetEventCallback(GX2EventType type, GX2EventCallbackFunction func, void *data) {
    if (type >= 5) return;
    callbacks[type] = { func, data };
    static bool started;
    if (func && !started) std::thread(tellEvents).detach();
    started |= func != nullptr;
}
void GX2GetEventCallback(GX2EventType type, GX2EventCallbackFunction *func, void **data) {
    if (type >= 5) return;
    if (func) *func = callbacks[type].func;
    if (data) *data = callbacks[type].data;
}
void latteFlipped() { flipped = true; }

void GX2WaitForVsync() { latteWaitRefresh(); }
void GX2WaitForFlip() {} // GX2SwapScanBuffers already waits for it here
void GX2SetSwapInterval(uint32_t interval) { swapInterval = interval; } // Every swap still takes one refresh
uint32_t GX2GetSwapInterval() { return swapInterval; }
#ifndef GUEST_UI // The app's refreshes are in ui.cpp
uint32_t LatteSwap();
void GX2SwapScanBuffers() {
    LatteSwap();
    latteFlipped();
}
#endif
BOOL GX2GetLastFrame(GX2ScanTarget target, GX2Texture *texture) {
    // The console gives what each screen showed before the app, also after the app has shown something. Nothing was there before here,
    // so it's black
    static void *images[2];
    const int screen = target == GX2_SCAN_TARGET_DRC;
    *texture = {};
    GX2Surface &s = texture->surface;
    s.dim = GX2_SURFACE_DIM_TEXTURE_2D;
    s.width = screen ? 854 : 1280; s.height = screen ? 480 : 720; s.depth = 1; s.mipLevels = 1;
    s.format = GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8;
    s.use = GX2SurfaceUse(0xB);
    s.tileMode = GX2_TILE_MODE_LINEAR_ALIGNED;
    GX2CalcSurfaceSizeAndAlignment(&s);
    s.format = GX2_SURFACE_FORMAT_SRGB_R8_G8_B8_A8; // As large
    if (!images[screen]) {
        images[screen] = memalign(s.alignment, s.imageSize);
        memset(images[screen], 0, s.imageSize);
    }
    s.image = images[screen];
    texture->viewNumMips = texture->viewNumSlices = 1;
    texture->compMap = 0x00010203;
    GX2InitTextureRegs(texture);
    return TRUE;
}
BOOL GX2GetLastFrameGamma(GX2ScanTarget, float *gamma) { *gamma = 1.0f; return TRUE; } // As on the console, which was never given one

int GX2GetMainCoreId() { return OSGetCoreId(); }
uint32_t GX2TempGetGPUVersion() { return 2; }

// There's nothing to capture the GPU's commands from, so no interface for it is taken
BOOL _GX2DebugSetCaptureInterface(GX2DebugCaptureInterface*) { return FALSE; }
void GX2DebugCaptureStart(const char*, GX2DebugCaptureStartFlags) {}
void GX2DebugCaptureEnd(GX2DebugCaptureEndFlags) {}
void GX2DebugCaptureFrame(const char*) {}
void GX2DebugCaptureFrames(const char*, uint32_t) {}
}
