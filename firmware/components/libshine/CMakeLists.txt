idf_component_register(
    SRCS
        "src/bitstream.c"
        "src/huffman.c"
        "src/info.c"
        "src/kernels.c"
        "src/kernels_arm.c"
        "src/kernels_x86.c"
        "src/l3bitstream.c"
        "src/l3loop.c"
        "src/l3mdct.c"
        "src/l3subband.c"
        "src/layer3.c"
        "src/precomputed_tables.c"
        "src/psy.c"
        "src/resample.c"
        "src/reservoir.c"
        "src/tables.c"
    INCLUDE_DIRS
        "src"
)

target_compile_definitions(${COMPONENT_LIB} PRIVATE SHINE_NO_ENVIRONMENT=1)
target_compile_options(${COMPONENT_LIB} PRIVATE -O3 -funroll-loops -fsigned-char -Wno-unused-function -Wno-sign-compare -Wno-unused-parameter -Wno-error=incompatible-pointer-types)
