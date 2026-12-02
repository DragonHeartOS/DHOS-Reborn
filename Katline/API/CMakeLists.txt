add_library(LibKatline OBJECT)

file(GLOB_RECURSE KATLINE_API_MODULE_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/*.cppm"
)

target_sources(LibKatline
    PUBLIC
        FILE_SET cxx_modules TYPE CXX_MODULES FILES
            ${KATLINE_API_MODULE_SOURCES}
)

set(KATLINE_API_CXX_FLAGS -ffreestanding -fno-stack-protector -fno-pic -mabi=sysv -mno-80387 -mno-mmx -mno-3dnow -mno-sse -mno-sse2 -mno-red-zone)

target_compile_options(LibKatline PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:${CXX_COMPILER_FLAGS} ${KATLINE_API_CXX_FLAGS}>
)

target_link_libraries(LibKatline PUBLIC CommonLib)

add_library(LibKatlineStatic STATIC $<TARGET_OBJECTS:LibKatline>)
target_link_libraries(LibKatlineStatic PUBLIC CommonLib)
