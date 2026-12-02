dhos_add_executable(VirtualFS
    SOURCES main.cpp
    OUTPUT_NAME "VirtualFS.exe"
    INCLUDE_DIRECTORIES "${CMAKE_SOURCE_DIR}/cxxstubs/include"
    LINK_LIBRARIES LibC CommonLib LibKatline LibKatlineStatic LibRuntime LibFileSystem
    LINKER_SCRIPT "${CMAKE_SOURCE_DIR}/Services/Bootstrap/linker.ld"
    STRIP
)
