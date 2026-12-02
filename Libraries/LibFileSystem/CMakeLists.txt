dhos_add_static_library(LibFileSystem
    SOURCES FileSystem.cpp Client.cpp Operations.cpp
    MODULE_SOURCES LibFileSystem.cppm Path.cppm
    PUBLIC_LINK_LIBRARIES CommonLib LibKatline
)
