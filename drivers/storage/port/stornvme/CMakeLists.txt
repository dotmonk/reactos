add_definitions(-DDEBUG)

list(APPEND SOURCE
    stornvme.c)

add_library(stornvme MODULE ${SOURCE} stornvme.rc)

set_module_type(stornvme kernelmodedriver)
add_importlibs(stornvme scsiport ntoskrnl hal)
