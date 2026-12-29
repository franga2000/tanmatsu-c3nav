# The libwebp decoder (libwebp/, a submodule at a release tag), built only with CONFIG_C3NAV_TILES_WEBP (see main/Kconfig.projbuild):
# what libwebp's own CMakeLists builds as webpdecoder, without its configure steps. The SIMD files for other architectures compile to nothing; the encoder's files are left out.
if(CONFIG_C3NAV_TILES_WEBP)
    set(WEBP_DIR ${CMAKE_CURRENT_LIST_DIR}/libwebp)
    file(GLOB WEBP_DEC_SRCS ${WEBP_DIR}/src/dec/*.c ${WEBP_DIR}/src/dsp/*.c ${WEBP_DIR}/src/utils/*.c)
    list(FILTER WEBP_DEC_SRCS EXCLUDE REGEX "/(cost|enc|lossless_enc|ssim)(_[a-z0-9_]+)?\\.c$|/(bit_writer|huffman_encode|quant_levels)_utils\\.c$")
    idf_component_register(SRCS ${WEBP_DEC_SRCS} INCLUDE_DIRS ${WEBP_DIR}/src PRIV_INCLUDE_DIRS ${WEBP_DIR})
    target_compile_options(${COMPONENT_LIB} PRIVATE -O2 -Wno-error)
else()
    idf_component_register()
endif()
