add_library(gsq_common STATIC xbe.cpp)
target_include_directories(gsq_common PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(gsq_common PRIVATE -Wall -Wextra)
