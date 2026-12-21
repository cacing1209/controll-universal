idf_component_register(SRCS "spi_link_slave.c"
                       INCLUDE_DIRS "include"
                       REQUIRES esp_driver_spi
                       PRIV_REQUIRES link_proto controller_log esp_driver_gpio)
