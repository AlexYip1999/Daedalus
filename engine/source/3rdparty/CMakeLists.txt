set(3RD_PARTY_FOLDER "ThirdParty")
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)

# imgui 暂时没接入（imgui.cmake 存在但未启用）。等 M4 之后需要在窗口里画
# 调试面板时再打开 —— 那时才有东西可调试。
#if(NOT TARGET imgui)
#    include(imgui.cmake)
#    set_target_properties(imgui PROPERTIES FOLDER ${3RD_PARTY_FOLDER}/imgui)
#endif()

if(NOT TARGET glfw)
    # 这三个必须用 CACHE 变量设置，不能用 option()：
    # glfw 自己的 CMakeLists 是用 CACHE 变量读它们的，option() 建的是普通变量，
    # 优先级更低，会被 glfw 的默认值覆盖 —— 表现是开始编译它的 examples/tests/docs。
    set(GLFW_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(GLFW_BUILD_TESTS    OFF CACHE BOOL "" FORCE)
    set(GLFW_BUILD_DOCS     OFF CACHE BOOL "" FORCE)
    set(GLFW_INSTALL        OFF CACHE BOOL "" FORCE)

    add_subdirectory(glfw)

    set_target_properties(glfw PROPERTIES FOLDER ${3RD_PARTY_FOLDER}/glfw)
    if(TARGET update_mappings)
        set_target_properties(update_mappings PROPERTIES FOLDER ${3RD_PARTY_FOLDER}/glfw)
    endif()
endif()
