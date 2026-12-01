# Only the source is board-gated. REQUIRES/INCLUDE_DIRS are UNCONDITIONAL because
# ESP-IDF expands component requirements before Kconfig is loaded; a guarded
# REQUIRES is dropped from the dependency graph (then model_init.c can't find
# st7735.h). See xprs_st7735/CMakeLists.txt for the full explanation.
if(CONFIG_XPRS_BOARD_TDONGLE_S3)
    set(srcs "model_init.c")
endif()
idf_component_register(
    SRCS ${srcs}
    INCLUDE_DIRS "."
    REQUIRES log nvs_flash xprs_common xprs_st7735
)
