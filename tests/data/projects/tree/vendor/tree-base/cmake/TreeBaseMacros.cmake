# The API of the package beyond its targets, as Qt's qt_add_executable: a program linking the library, and where the
# files of its tree are.
get_filename_component(_treebase_prefix "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)
set(TREEBASE_GREETING "${_treebase_prefix}/share/treebase/greeting.txt")

function(treebase_add_app target)
  add_executable(${target} ${ARGN})
  target_link_libraries(${target} PRIVATE TreeBase::treebase)
  target_compile_definitions(${target} PRIVATE TREEBASE_APP=1)
endfunction()
