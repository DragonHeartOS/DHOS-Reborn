dhos_add_executable(Init
    SOURCES main.cpp
    OUTPUT_NAME "Init.exe"
    INCLUDE_DIRECTORIES "${CMAKE_SOURCE_DIR}/cxxstubs/include"
    LINK_LIBRARIES LibC CommonLib LibKatline LibKatlineStatic LibRuntime LibFileSystem LibConfig
    LINKER_SCRIPT "${CMAKE_SOURCE_DIR}/Services/Bootstrap/linker.ld"
    STRIP
)
