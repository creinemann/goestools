# goescomposite (USRadioguy addition): stitch full disks from several
# satellites into one flat map. Needs OpenCV, like goesproc.
find_package(PkgConfig)
pkg_check_modules(OPENCV opencv)
if(NOT OPENCV_FOUND)
  pkg_check_modules(OPENCV REQUIRED opencv4)
endif()

add_executable(goescomposite goescomposite.cc)
add_sanitizers(goescomposite)
install(TARGETS goescomposite COMPONENT goestools RUNTIME DESTINATION bin)
target_link_libraries(goescomposite nlohmann_json)
target_link_libraries(goescomposite opencv_core opencv_imgproc)
target_include_directories(goescomposite PRIVATE ${OPENCV_INCLUDE_DIRS})
if(${OPENCV_VERSION} VERSION_GREATER 3.0)
  target_link_libraries(goescomposite opencv_imgcodecs)
else()
  target_link_libraries(goescomposite opencv_highgui)
endif()
