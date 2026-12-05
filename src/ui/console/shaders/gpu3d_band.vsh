; $MODE = "UniformRegister"
; $ATTRIB_VARS[0].name = "position"
; $ATTRIB_VARS[0].type = "float4"
; $ATTRIB_VARS[0].location = 0
; $ATTRIB_VARS[1].name = "tex_coords"
; $ATTRIB_VARS[1].type = "float4"
; $ATTRIB_VARS[1].location = 1
; $ATTRIB_VARS[2].name = "vtx_color"
; $ATTRIB_VARS[2].type = "float4"
; $ATTRIB_VARS[2].location = 2
; $ATTRIB_VARS[3].name = "vtx_attr"
; $ATTRIB_VARS[3].type = "float4"
; $ATTRIB_VARS[3].location = 3
; $ATTRIB_VARS[4].name = "band_coords"
; $ATTRIB_VARS[4].type = "float4"
; $ATTRIB_VARS[4].location = 4
; $ATTRIB_VARS[5].name = "band_q"
; $ATTRIB_VARS[5].type = "float4"
; $ATTRIB_VARS[5].location = 5
; $SPI_VS_OUT_CONFIG.VS_EXPORT_COUNT = 4
; $NUM_SPI_VS_OUT_ID = 2
; $SPI_VS_OUT_ID[0].SEMANTIC_0 = 0
; $SPI_VS_OUT_ID[0].SEMANTIC_1 = 1
; $SPI_VS_OUT_ID[0].SEMANTIC_2 = 2
; $SPI_VS_OUT_ID[0].SEMANTIC_3 = 3
; $SPI_VS_OUT_ID[1].SEMANTIC_0 = 4

; Passes the vertices of polygons cut into bands on, like gpu3d.vsh, with the values the band shaders work texture
; coordinates out from: R2.xy has the distances to the band's left and right edges, R5 the edges' S over W, then T over
; W, and R6.xy their 1/W, right then left, all times this vertex's W
00 CALL_FS NO_BARRIER
01 EXP_DONE: POS0, R1
02 EXP: PARAM0, R2 NO_BARRIER
03 EXP: PARAM1, R3 NO_BARRIER
04 EXP: PARAM2, R4 NO_BARRIER
05 EXP: PARAM3, R5 NO_BARRIER
06 EXP_DONE: PARAM4, R6 NO_BARRIER
END_OF_PROGRAM
