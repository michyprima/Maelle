; $MODE = "UniformRegister"
; $ATTRIB_VARS[0].name = "position"
; $ATTRIB_VARS[0].type = "float4"
; $ATTRIB_VARS[0].location = 0
; $ATTRIB_VARS[1].name = "value"
; $ATTRIB_VARS[1].type = "float4"
; $ATTRIB_VARS[1].location = 1
; $SAMPLER_VARS[0].name = "nearest"
; $SAMPLER_VARS[0].type = "sampler2D"
; $SAMPLER_VARS[0].location = 2
; $SAMPLER_VARS[1].name = "filtered"
; $SAMPLER_VARS[1].type = "sampler2D"
; $SAMPLER_VARS[1].location = 5
; $SPI_VS_OUT_CONFIG.VS_EXPORT_COUNT = 1
; $NUM_SPI_VS_OUT_ID = 1
; $SPI_VS_OUT_ID[0].SEMANTIC_0 = 0
; $SPI_VS_OUT_ID[0].SEMANTIC_1 = 1

; Two texels that the vertex shader reads: the value has a coordinate for each
00 CALL_FS NO_BARRIER
01 TEX: ADDR(32) CNT(2)
    0  SAMPLE_LZ R3, R2.xy00, t2, s2
    1  SAMPLE_L R4, R2.zw00, t5, s5
02 EXP_DONE: POS0, R1
03 EXP: PARAM0, R3 NO_BARRIER
04 EXP_DONE: PARAM1, R4 NO_BARRIER
END_OF_PROGRAM
