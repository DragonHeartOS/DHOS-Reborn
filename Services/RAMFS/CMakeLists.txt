dhos_add_executable(RAMFS
    SOURCES main.cpp
    OUTPUT_NAME "RAMFS.exe"
    INCLUDE_DIRECTORIES "${CMAKE_SOURCE_DIR}/cxxstubs/include"
    LINK_LIBRARIES LibC CommonLib LibKatline LibKatlineStatic LibRuntime LibFileSystem
    LINKER_SCRIPT "${CMAKE_SOURCE_DIR}/Services/Bootstrap/linker.ld"
    STRIP
)
