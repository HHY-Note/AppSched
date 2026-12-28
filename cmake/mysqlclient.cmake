# 将官方客户端库按运行时名称放在 build/lib，供同级 bin 中的程序加载。
set(mysqlclient_dir "${PROJECT_SOURCE_DIR}/third_party/mysqlclient")
set(mysqlclient_lib "${CMAKE_LIBRARY_OUTPUT_DIRECTORY}/libmysqlclient.so.24")
configure_file("${mysqlclient_dir}/lib/libmysqlclient.so.24" "${mysqlclient_lib}" COPYONLY)

add_library(mysqlclient SHARED IMPORTED)
set_target_properties(mysqlclient PROPERTIES
    IMPORTED_LOCATION "${mysqlclient_lib}"
    INTERFACE_INCLUDE_DIRECTORIES "${mysqlclient_dir}/include")
