; $MODE = "UniformRegister"
; $ATTRIB_VARS[0].name = "position"
; $ATTRIB_VARS[0].type = "float4"
; $ATTRIB_VARS[0].location = 0
; $ATTRIB_VARS[1].name = "value"
; $ATTRIB_VARS[1].type = "float4"
; $ATTRIB_VARS[1].location = 1
; $SPI_VS_OUT_CONFIG.VS_EXPORT_COUNT = 0
; $NUM_SPI_VS_OUT_ID = 1
; $SPI_VS_OUT_ID[0].SEMANTIC_0 = 0

; A position and one value to interpolate, both as they are in the vertex
00 CALL_FS NO_BARRIER
01 EXP_DONE: POS0, R1
02 EXP_DONE: PARAM0, R2 NO_BARRIER
END_OF_PROGRAM
