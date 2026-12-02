dhos_add_static_library(LibConfig
    SOURCES Parser.cpp
    MODULE_SOURCES LibConfig.cppm
    PUBLIC_LINK_LIBRARIES CommonLib
)
