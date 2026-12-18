add_executable(gsqrecomp
  src/main.cpp
  src/analysis.cpp
  src/emitter.cpp
  src/lifter.cpp)
target_link_libraries(gsqrecomp PRIVATE gsq_common Zydis)
target_compile_options(gsqrecomp PRIVATE -Wall -Wextra)
