add_executable(todo_server main.cc)
target_link_libraries(todo_server PRIVATE
  featurehub::openfeature httplib::httplib)
