dhos_add_executable(FATFS
    SOURCES main.cpp
    MODULE_SOURCES FAT32.cppm
    OUTPUT_NAME "FATFS.exe"
    INCLUDE_DIRECTORIES "${CMAKE_SOURCE_DIR}/cxxstubs/include"
    LINK_LIBRARIES LibC CommonLib LibKatline LibKatlineStatic LibRuntime LibFileSystem LibBlockDevice
    LINKER_SCRIPT "${CMAKE_SOURCE_DIR}/Services/Bootstrap/linker.ld"
    STRIP
)
