; $MODE = "UniformRegister"
; $UNIFORM_VARS[0].name = "rowParams"
; $UNIFORM_VARS[0].type = "float4"
; $UNIFORM_VARS[0].count = 2
; $UNIFORM_VARS[0].offset = 0
; $UNIFORM_VARS[0].block = -1
; $ATTRIB_VARS[0].name = "corner"
; $ATTRIB_VARS[0].type = "float4"
; $ATTRIB_VARS[0].location = 0
; $ATTRIB_VARS[1].name = "row_place"
; $ATTRIB_VARS[1].type = "float4"
; $ATTRIB_VARS[1].location = 1
; $ATTRIB_VARS[2].name = "row_depth"
; $ATTRIB_VARS[2].type = "float4"
; $ATTRIB_VARS[2].location = 2
; $ATTRIB_VARS[3].name = "row_tex"
; $ATTRIB_VARS[3].type = "float4"
; $ATTRIB_VARS[3].location = 3
; $ATTRIB_VARS[4].name = "row_rg"
; $ATTRIB_VARS[4].type = "float4"
; $ATTRIB_VARS[4].location = 4
; $ATTRIB_VARS[5].name = "row_b"
; $ATTRIB_VARS[5].type = "float4"
; $ATTRIB_VARS[5].location = 5
; $ATTRIB_VARS[6].name = "row_attr"
; $ATTRIB_VARS[6].type = "float4"
; $ATTRIB_VARS[6].location = 6
; $ATTRIB_VARS[7].name = "row_bounds"
; $ATTRIB_VARS[7].type = "float4"
; $ATTRIB_VARS[7].location = 7
; $ATTRIB_VARS[8].name = "row_edge"
; $ATTRIB_VARS[8].type = "float4"
; $ATTRIB_VARS[8].location = 8
; $SPI_VS_OUT_CONFIG.VS_EXPORT_COUNT = 3
; $NUM_SPI_VS_OUT_ID = 1
; $SPI_VS_OUT_ID[0].SEMANTIC_0 = 0
; $SPI_VS_OUT_ID[0].SEMANTIC_1 = 1
; $SPI_VS_OUT_ID[0].SEMANTIC_2 = 2
; $SPI_VS_OUT_ID[0].SEMANTIC_3 = 3

; Makes a corner of a quad covering part of a polygon's row, for polygons drawn a row at a time, giving the pixel
; shaders the same values gpu3d.vsh passes them for those quads' vertices. Each row is one instance with its record,
; and its 4 vertices are the corners, which only say which end (R1.x, 0 or 1) and whether the bottom (R1.y).
; R2: the quad's first and last X, its row and W
; R3: where the span's values start (x1), 1 over how far they go (0 for a span of one pixel), and the depth position at
;     x1 and how much it changes from there to the end
; R4: S at x1 and its change to the end, then T; R5: red, then green; R6: blue, then alpha and the ID and flags
; R7: the second depth value at x1 and its change, then the value before it; R8: the texel bounds
; R9: the edge coverage value at the quad's first and last X
; C0: the X and Y scale to clip space, how far vertices move right and down (half a pixel less the edge bias), and the
;     edge bias; C1: -1, and the value marking no edge distance
; The DS works out its values at a point just past the pixel corner, the corner less the edge bias, as a fraction of
; the way from x1 to the end of the span, which is how far each value changes from x1.
; One instruction a group, so none of the rules for packing groups apply.
00 CALL_FS NO_BARRIER
01 ALU: ADDR(32) CNT(27)
    0  x: ADD R10.x, R2.y, -R2.x
    1  x: MULADD R10.x, R1.x, R10.x, R2.x
    2  y: ADD R10.y, R2.z, R1.y
    3  z: ADD R10.z, R10.x, -C0.w
    4  z: ADD R10.z, R10.z, -R3.x
    5  z: MUL R10.z, R10.z, R3.y
    6  x: ADD R11.x, R10.x, C0.z
    7  x: MULADD R11.x, R11.x, C0.x, C1.x
    8  x: MUL R11.x, R11.x, R2.w
    9  y: ADD R11.y, R10.y, C0.z
   10  y: MULADD R11.y, -R11.y, C0.y, 1.0f
   11  y: MUL R11.y, R11.y, R2.w
   12  z: MULADD R11.z, R3.w, R10.z, R3.z
   13  w: MOV R11.w, R2.w
   14  x: MULADD R12.x, R4.y, R10.z, R4.x
   15  y: MULADD R12.y, R4.w, R10.z, R4.z
   16  z: ADD R12.z, R9.y, -R9.x
   17  z: MULADD R12.z, R12.z, R1.x, R9.x
   18  w: MOV R12.w, C1.y
   19  x: MULADD R13.x, R5.y, R10.z, R5.x
   20  y: MULADD R13.y, R5.w, R10.z, R5.z
   21  z: MULADD R13.z, R6.y, R10.z, R6.x
   22  w: MOV R13.w, R6.z
   23  x: MOV R14.x, R6.w
   24  y: MOV R14.y, C1.y
   25  z: MOV R14.z, R7.z
   26  w: MULADD R14.w, R7.y, R10.z, R7.x
02 EXP_DONE: POS0, R11
03 EXP: PARAM0, R12 NO_BARRIER
04 EXP: PARAM1, R13 NO_BARRIER
05 EXP: PARAM2, R14 NO_BARRIER
06 EXP_DONE: PARAM3, R8 NO_BARRIER
END_OF_PROGRAM
