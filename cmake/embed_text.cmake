# cmake/embed_text.cmake — Embed a text file into a C header as a null-terminated byte array.
# Usage: cmake -DIN=path/to/in.cl -DOUT=path/to/out.h -DSYM=NR_OPENCL_XE2_SRC -P cmake/embed_text.cmake
file(READ "${IN}" HEX_CONTENT HEX)
# Break into 16-byte (32-hex-char) lines so MSVC never hits C1091 line-length limits.
string(REGEX REPLACE "................................" "\\0\n" HEX_LINES "${HEX_CONTENT}")
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," CSV_LINES "${HEX_LINES}")
set(OUT_CONTENT "/* Generated from ${IN}; do not edit. */\n")
string(APPEND OUT_CONTENT "static const unsigned char ${SYM}_BYTES[] = {\n${CSV_LINES}0x00\n};\n")
string(APPEND OUT_CONTENT "static const char *const ${SYM} = (const char *)${SYM}_BYTES;\n")
file(WRITE "${OUT}" "${OUT_CONTENT}")
