# detools (sequential patch apply) + heatshrink decoder, vendored.
idf_component_register(SRCS "detools.c" "heatshrink_decoder.c"
                       INCLUDE_DIRS ".")
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-unused-parameter -Wno-sign-compare)
