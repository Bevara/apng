cmake_minimum_required(VERSION 3.7)
project(Filters)

include(filters.cmake)

add_definitions(-fpic)

SET(APNG_SRC
        ${CMAKE_CURRENT_SOURCE_DIR}/dec_apng.c
        ${CMAKE_CURRENT_SOURCE_DIR}/apng_decode.c
)

SET(APNG_LIBS
        ${CMAKE_CURRENT_SOURCE_DIR}/lib/libpng16.a
)

SET(APNG_INC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

add_filter(apng
        "${APNG_SRC}"
        "${APNG_LIBS}"
        []
        ""
        "${APNG_INC}"
        "--use-port=zlib"
        "1")
