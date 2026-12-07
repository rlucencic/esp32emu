# usernet: a user-mode network (a NAT through the host's sockets) for the
# machines' Ethernet: platform independent (POSIX sockets on the PC, lwIP's
# on the boards); tests in test/
idf_component_register(SRCS "usernet.c"
                       INCLUDE_DIRS "include"
                       REQUIRES lwip)
