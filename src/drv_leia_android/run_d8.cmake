# Copyright 2026, Leia Inc / DisplayXR
# SPDX-License-Identifier: Apache-2.0
#
# cmake -DCLASSES=<dir> -DD8=<d8> -DJAR=<android.jar> -DOUTDIR=<dir> -P run_d8.cmake
# d8 over every .class javac wrote (inner classes included; their names are not known up front).
file(GLOB_RECURSE _classes "${CLASSES}/*.class")
if(NOT _classes)
    message(FATAL_ERROR "run_d8: no .class files under ${CLASSES}")
endif()
execute_process(COMMAND "${D8}" --release --min-api 26 --lib "${JAR}" --output "${OUTDIR}" ${_classes}
                RESULT_VARIABLE _r)
if(NOT _r EQUAL 0)
    message(FATAL_ERROR "run_d8: d8 failed (${_r})")
endif()
