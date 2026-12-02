add_library(libmicros3 STATIC
    aws_chunked.cpp
    bucket_handlers.cpp
    buckets.cpp
    clock.cpp
    conditions.cpp
    config.cpp
    cors.cpp
    cors_handlers.cpp
    db.cpp
    delete_objects_handler.cpp
    digest.cpp
    handlers.cpp
    http.cpp
    list_handlers.cpp
    listing.cpp
    multipart_handlers.cpp
    object_handlers.cpp
    objects.cpp
    router.cpp
    server.cpp
    service.cpp
    sigv4.cpp
    staged_body.cpp
    store.cpp
    tls.cpp
    uploads.cpp
    ui_api.cpp
    url.cpp
    xml.cpp
    "${MICROS3_UI_ASSETS_CPP}"
)
add_dependencies(libmicros3 ui_assets)
set_target_properties(libmicros3 PROPERTIES OUTPUT_NAME micros3)
target_include_directories(libmicros3 PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(libmicros3
    PUBLIC
        sqlite3
        nlohmann_json::nlohmann_json
        pugixml::pugixml
    PRIVATE
        uwebsockets
        OpenSSL::SSL
        OpenSSL::Crypto
        zlibstatic
)
