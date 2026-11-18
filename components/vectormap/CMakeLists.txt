idf_component_register(SRCS "vectormap.c" "themes.c" INCLUDE_DIRS "include" REQUIRES heap PRIV_REQUIRES esp_timer
                       EMBED_FILES "data/world.bin")
