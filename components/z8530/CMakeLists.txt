# The Zilog Z8530 SCC, asynchronous mode (include/z8530.h): the serial
# ports of esp32sun (the SPARCstation 1's ttya, ttyb, keyboard and mouse)
# and esp32sgi (the IRIS Indigo's console); platform independent
idf_component_register(SRCS "z8530.c"
                       INCLUDE_DIRS "include"
                       LDFRAGMENTS linker.lf)
target_compile_options(${COMPONENT_LIB} PRIVATE -O2)
