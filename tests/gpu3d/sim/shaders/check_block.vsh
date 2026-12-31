; $MODE = "UniformBlock"
; $ATTRIB_VARS[0].name = "position"
; $ATTRIB_VARS[0].type = "float4"
; $ATTRIB_VARS[0].location = 0
; $ATTRIB_VARS[1].name = "value"
; $ATTRIB_VARS[1].type = "float4"
; $ATTRIB_VARS[1].location = 1
; $UNIFORM_BLOCKS[0].name = "places"
; $UNIFORM_BLOCKS[0].offset = 1
; $UNIFORM_BLOCKS[0].size = 256
; $UNIFORM_BLOCKS[1].name = "scales"
; $UNIFORM_BLOCKS[1].offset = 3
; $UNIFORM_BLOCKS[1].size = 512
; $SPI_VS_OUT_CONFIG.VS_EXPORT_COUNT = 0
; $NUM_SPI_VS_OUT_ID = 1
; $SPI_VS_OUT_ID[0].SEMANTIC_0 = 0

; A position moved by one uniform block, and a value scaled by another one's second 16 vectors
00 CALL_FS NO_BARRIER
01 ALU: ADDR(32) CNT(8) KCACHE0(CB1:0-15) KCACHE1(CB3:16-31)
    0  x: ADD R1.x, R1.x, KC0[2].x
       y: ADD R1.y, R1.y, KC0[2].y
       z: ADD R1.z, R1.z, KC0[2].z
       w: ADD R1.w, R1.w, KC0[2].w
    1  x: MUL R2.x, R2.x, KC1[1].x
       y: MUL R2.y, R2.y, KC1[1].y
       z: MUL R2.z, R2.z, KC1[1].z
       w: MUL R2.w, R2.w, KC1[1].w
02 EXP_DONE: POS0, R1
03 EXP_DONE: PARAM0, R2 NO_BARRIER
END_OF_PROGRAM
