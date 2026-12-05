# A text terminal on a serial line, drawn into the picture (ttya while
# there's no framebuffer): platform independent; tests in test/
idf_component_register(SRCS "term.c" "gallant12x22.c"
                       INCLUDE_DIRS "include")
target_compile_options(${COMPONENT_LIB} PRIVATE -O2)
