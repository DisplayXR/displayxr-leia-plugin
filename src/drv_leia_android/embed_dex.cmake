# Copyright 2026, Leia Inc / DisplayXR
# SPDX-License-Identifier: Apache-2.0
#
# cmake -DIN=<classes.dex> -DOUT=<file.c> -P embed_dex.cmake
# Writes the dex as a C byte array for leia_display_config_android.cpp.
file(READ "${IN}" _hex HEX)
string(LENGTH "${_hex}" _len)
math(EXPR _n "${_len} / 2")
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," _bytes "${_hex}")
string(REGEX REPLACE "((0x[0-9a-f][0-9a-f],){16})" "\\1\n" _bytes "${_bytes}")
file(WRITE "${OUT}"
    "// Generated from DisplayConfigBridge.java by embed_dex.cmake. Do not edit.\n"
    "#include <stddef.h>\n"
    "const unsigned char leia_dcfg_dex[] = {\n${_bytes}\n};\n"
    "const size_t leia_dcfg_dex_size = ${_n};\n")
