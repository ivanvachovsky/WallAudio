file(GLOB SRC_FILES "src/*.c")

idf_component_register(
    SRCS ${SRC_FILES}
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "src"
)

# zamp: the front end's many small buffers go to the external memory (wake.c)
target_compile_options(${COMPONENT_LIB} PRIVATE -O2 -include ${CMAKE_CURRENT_LIST_DIR}/ext_alloc.h)
