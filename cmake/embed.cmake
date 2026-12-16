# Usage: cmake -DIN=<file> -DOUT=<header> -DNAME=<symbol> -P embed.cmake
# Emits a byte array (string literals hit MSVC's length limit for large files).
file(READ "${IN}" hex HEX)
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," bytes "${hex}")
file(WRITE "${OUT}" "#pragma once\n#include <cstddef>\ninline constexpr unsigned char ${NAME}[] = {${bytes}};\ninline constexpr std::size_t ${NAME}Size = sizeof(${NAME});\n")
