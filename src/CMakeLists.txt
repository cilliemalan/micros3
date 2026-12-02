add_executable(micros3 main.cpp)
target_link_libraries(micros3 PRIVATE libmicros3)

# Static link (design.md, D4). MICROS3_STATIC is defined in the root
# CMakeLists.txt, since it also selects static OpenSSL libraries.
if(MICROS3_STATIC AND NOT (WIN32 OR APPLE))
    target_link_options(micros3 PRIVATE -static)
endif()
