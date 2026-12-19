idf_component_register(
    SRCS "config_parser.c" "uart_proto.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES log
)
