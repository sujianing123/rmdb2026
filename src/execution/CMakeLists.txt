set(SOURCES execution_manager.cpp aggregate_query_handler.cpp semi_join_query_handler.cpp)
add_library(execution STATIC ${SOURCES})

target_link_libraries(execution system record transaction planner)
