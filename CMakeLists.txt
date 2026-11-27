if(CONFIG_KEY_LIGHTING)
  zephyr_library_named(key_lighting)
  # ZMK keeps its headers private to the app target.
  zephyr_library_include_directories(include ${APPLICATION_SOURCE_DIR}/include)
  zephyr_library_sources(src/key_lighting.c)
endif()
