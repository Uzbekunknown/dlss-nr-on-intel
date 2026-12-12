# cmake/embed_text.cmake — Embed a text file into a C header as a null-terminated byte array.
# Usage: cmake -DIN=path/to/in.cl -DOUT=path/to/out.h -DSYM=NR_OPENCL_XE2_SRC -P cmake/embed_text.cmake
file(READ "${IN}" HEX_CONTENT HEX)
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," CSV_BYTES "${HEX_CONTENT}")
set(OUT_CONTENT "/* Generated from ${IN}; do not edit. */\n")
string(APPEND OUT_CONTENT "static const unsigned char ${SYM}_BYTES[] = {\n${CSV_BYTES}0x00\n};\n")
string(APPEND OUT_CONTENT "static const char *const ${SYM} = (const char *)${SYM}_BYTES;\n")
file(WRITE "${OUT}" "${OUT_CONTENT}")
