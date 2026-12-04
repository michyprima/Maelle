; $MODE = "UniformRegister"
; $UNIFORM_VARS[0].name = "rowParams"
; $UNIFORM_VARS[0].type = "float4"
; $UNIFORM_VARS[0].count = 4
; $UNIFORM_VARS[0].offset = 0
; $UNIFORM_VARS[0].block = -1
; $ATTRIB_VARS[0].name = "corner"
; $ATTRIB_VARS[0].type = "float4"
; $ATTRIB_VARS[0].location = 0
; $ATTRIB_VARS[1].name = "row_z"
; $ATTRIB_VARS[1].type = "int4"
; $ATTRIB_VARS[1].location = 1
; $ATTRIB_VARS[2].name = "row_rg"
; $ATTRIB_VARS[2].type = "int4"
; $ATTRIB_VARS[2].location = 2
; $ATTRIB_VARS[3].name = "row_bs"
; $ATTRIB_VARS[3].type = "int4"
; $ATTRIB_VARS[3].location = 3
; $ATTRIB_VARS[4].name = "row_tx"
; $ATTRIB_VARS[4].type = "int4"
; $ATTRIB_VARS[4].location = 4
; $ATTRIB_VARS[5].name = "row_place"
; $ATTRIB_VARS[5].type = "int4"
; $ATTRIB_VARS[5].location = 5
; $ATTRIB_VARS[6].name = "row_bounds"
; $ATTRIB_VARS[6].type = "float4"
; $ATTRIB_VARS[6].location = 6
; $ATTRIB_VARS[7].name = "row_misc"
; $ATTRIB_VARS[7].type = "float4"
; $ATTRIB_VARS[7].location = 7
; $SPI_VS_OUT_CONFIG.VS_EXPORT_COUNT = 3
; $NUM_SPI_VS_OUT_ID = 1
; $SPI_VS_OUT_ID[0].SEMANTIC_0 = 0
; $SPI_VS_OUT_ID[0].SEMANTIC_1 = 1
; $SPI_VS_OUT_ID[0].SEMANTIC_2 = 2
; $SPI_VS_OUT_ID[0].SEMANTIC_3 = 3

; Makes a corner of a quad covering part of a polygon's row, for polygons drawn a row at a time, giving the pixel
; shaders the same values gpu3d.vsh passes them for those quads' vertices. Each quad is one instance with its record,
; and its 4 vertices are the corners, which only say which end (R1.x, 0 or 1) and whether the bottom (R1.y).
; The record has the software renderer's span as it is, in integers, converted here:
; R2: depth at the span's start and end; R3: red at the start and end, then green; R4: blue, then S
; R5: T, then where the span's values start and end (x1 and x4, one past its last pixel)
; R6: the quad's first and last X, its row and W
; R7: the texel bounds; R8: alpha, the ID and flags, and the edge coverage value at the quad's first and last X
; C0: the X and Y scale to clip space, how far vertices move right and down (half a pixel less the edge bias), and the
;     edge bias; C1: -1, the value marking no edge distance, 1/512 and 1/32; C2: 1 for W-buffering or 0, the smallest W,
;     1/2^24 and 1/16; C3: 1/(8*63)
; Values are worked out like the DS does, at a point just past the pixel corner, the corner less the edge bias, as the
; fraction of the way from x1 to x4 (0 for a span of one pixel). Texture coordinates are brought just past where the
; DS's rounding down would put them, by 1/512 less 1/32 over the span's length.
; One instruction a group, so none of the rules for packing groups apply.
00 CALL_FS NO_BARRIER
01 ALU: ADDR(32) CNT(65)
    0  t: INT_TO_FLT R2.x, R2.x
    1  t: INT_TO_FLT R2.y, R2.y
    2  t: INT_TO_FLT R3.x, R3.x
    3  t: INT_TO_FLT R3.y, R3.y
    4  t: INT_TO_FLT R3.z, R3.z
    5  t: INT_TO_FLT R3.w, R3.w
    6  t: INT_TO_FLT R4.x, R4.x
    7  t: INT_TO_FLT R4.y, R4.y
    8  t: INT_TO_FLT R4.z, R4.z
    9  t: INT_TO_FLT R4.w, R4.w
   10  t: INT_TO_FLT R5.x, R5.x
   11  t: INT_TO_FLT R5.y, R5.y
   12  t: INT_TO_FLT R5.z, R5.z
   13  t: INT_TO_FLT R5.w, R5.w
   14  t: INT_TO_FLT R6.x, R6.x
   15  t: INT_TO_FLT R6.y, R6.y
   16  t: INT_TO_FLT R6.z, R6.z
   17  t: INT_TO_FLT R6.w, R6.w
   18  x: ADD R9.x, R6.y, -R6.x
   19  x: MULADD R9.x, R1.x, R9.x, R6.x
   20  y: ADD R9.y, R6.z, R1.y
   21  w: ADD R9.w, R5.w, -R5.z
   22  z: MAX R9.z, R9.w, 1.0f
   23  t: RECIP_IEEE R9.z, R9.z
   24  y: CNDGT R10.y, R9.w, R9.z, 0.0f
   25  w: MULADD R10.w, -R9.z, C1.w, C1.z
   26  z: ADD R10.z, R9.x, -C0.w
   27  z: ADD R10.z, R10.z, -R5.z
   28  z: MUL R10.z, R10.z, R10.y
   29  x: ADD R10.x, R2.y, -R2.x
   30  x: MULADD R10.x, R10.x, R10.z, R2.x
   31  x: ADD R11.x, R9.x, C0.z
   32  x: MULADD R11.x, R11.x, C0.x, C1.x
   33  x: MUL R11.x, R11.x, R6.w
   34  y: ADD R11.y, R9.y, C0.z
   35  y: MULADD R11.y, -R11.y, C0.y, 1.0f
   36  y: MUL R11.y, R11.y, R6.w
   37  z: MUL R11.z, R10.x, C2.z
   38  z: MUL R11.z, R11.z, R6.w
   39  z: CNDE R11.z, C2.x, R11.z, C2.y
   40  w: MOV R11.w, R6.w
   41  x: ADD R12.x, R4.w, -R4.z
   42  x: MULADD R12.x, R12.x, R10.z, R4.z
   43  x: MULADD R12.x, R12.x, C2.w, -R10.w
   44  y: ADD R12.y, R5.y, -R5.x
   45  y: MULADD R12.y, R12.y, R10.z, R5.x
   46  y: MULADD R12.y, R12.y, C2.w, -R10.w
   47  z: ADD R12.z, R8.w, -R8.z
   48  z: MULADD R12.z, R12.z, R1.x, R8.z
   49  w: MOV R12.w, C1.y
   50  x: ADD R13.x, R3.y, -R3.x
   51  x: MULADD R13.x, R13.x, R10.z, R3.x
   52  x: MUL R13.x, R13.x, C3.x
   53  y: ADD R13.y, R3.w, -R3.z
   54  y: MULADD R13.y, R13.y, R10.z, R3.z
   55  y: MUL R13.y, R13.y, C3.x
   56  z: ADD R13.z, R4.y, -R4.x
   57  z: MULADD R13.z, R13.z, R10.z, R4.x
   58  z: MUL R13.z, R13.z, C3.x
   59  w: MOV R13.w, R8.x
   60  x: MOV R14.x, R8.y
   61  y: MOV R14.y, C1.y
   62  z: CNDE R14.z, C2.x, R6.w, 1.0f
   63  w: MUL R14.w, R10.x, R6.w
   64  w: CNDE R14.w, C2.x, R14.w, R6.w
02 EXP_DONE: POS0, R11
03 EXP: PARAM0, R12 NO_BARRIER
04 EXP: PARAM1, R13 NO_BARRIER
05 EXP: PARAM2, R14 NO_BARRIER
06 EXP_DONE: PARAM3, R7 NO_BARRIER
END_OF_PROGRAM
