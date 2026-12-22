# The engine is header-only (src/book, src/models, src/utils).
add_library(libexchange INTERFACE)
target_include_directories(libexchange INTERFACE ${PROJECT_SOURCE_DIR}/src)
