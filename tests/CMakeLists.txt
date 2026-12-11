add_executable(vlcvideooutputtest
    vlcvideooutputtest.cpp
    ../src/backend-vlc/vlcvideooutput.cpp)
target_link_libraries(vlcvideooutputtest Qt6::Gui KF6::I18n)
add_test(NAME vlcvideooutputtest COMMAND vlcvideooutputtest)

add_executable(vlcplaybacktest
    vlcplaybacktest.cpp
    ../src/backend-vlc/vlcvideooutput.cpp)
target_link_libraries(vlcplaybacktest Qt6::Gui KF6::I18n ${VLC_LIBRARY})
add_test(NAME vlcplaybacktest COMMAND vlcplaybacktest)
set_tests_properties(vlcplaybacktest PROPERTIES LABELS integration TIMEOUT 30)
