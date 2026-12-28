cmake_minimum_required(VERSION 3.21)

project(
    Vahlok_Conduit
    VERSION 1.0.0
    LANGUAGES CXX
)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# Find dependencies
find_package(nlohmann_json CONFIG REQUIRED)
find_package(directxtk CONFIG REQUIRED)
find_package(ZLIB REQUIRED)   # C: Where Is It's plugin reader (compressed records) # DDS loader for the live texture reload

# Disable CommonLibSSE tests and VR
set(BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(ENABLE_SKYRIM_VR OFF CACHE BOOL "" FORCE)

# CommonLibSSE-NG from local clone
add_subdirectory(extern/CommonLibSSE-NG)

# two DLLs.
#  HOST  Vahlok_Conduit.dll       (SKSE loads it; permanent): the pipe, event sinks, task queue, recorder, replayer,
#                                  and the loader for the logic DLL.
#  LOGIC Vahlok_ConduitLogic.dll  (the host loads it from SKSE\Plugins\Vahlok_Conduit\, via a shadow copy, and can
#                                  unload and reload it live): Protocol's registry and every manager.
# The CRT is static, so each DLL has its own heap: only plain C data crosses (HostApi.h).
set(HOST_SOURCES
    src/Clock.cpp
    src/EnbBridge.cpp
    src/EventSystem.cpp
    src/FrameTimes.cpp
    src/Main.cpp
    src/PipeServer.cpp
    src/Recorder.cpp
    src/Replayer.cpp
    src/TaskQueue.cpp
    src/HostSide.cpp
)
set(LOGIC_SOURCES
    src/CameraAim.cpp
    src/ConditionCheck.cpp
    src/MenuControl.cpp
    src/Watch.cpp
    src/McmBackup.cpp
    src/TestScene.cpp
    src/Performance.cpp
    src/ActorEdit.cpp
    src/StoryEvent.cpp
    src/MeshInspect.cpp
    src/PathCheck.cpp
    src/Clock.cpp
    src/CombatAnalysis.cpp
    src/Integrations.cpp
    src/InventoryManager.cpp
    src/NPCManager.cpp
    src/PapyrusBridge.cpp
    src/PlayerQueries.cpp
    src/ScriptStats.cpp
    src/Protocol.cpp
    src/QuestManager.cpp
    src/RecordPreview.cpp
    src/RefEdit.cpp
    src/TaskQueue.cpp
    src/TextureReload.cpp
    src/ScriptReload.cpp
    src/UIManager.cpp
    src/UtilityManager.cpp
    src/WorldManager.cpp
    src/LogicSide.cpp
    src/WhereIsIt.cpp
)
# C: Where Is It 1.0.0's item index (uniwars, GPL-3.0), logic DLL only
file(GLOB WHEREISIT_SOURCES CONFIGURE_DEPENDS src/whereisit/*.cpp)
list(APPEND LOGIC_SOURCES ${WHEREISIT_SOURCES})

function(conduit_dll target outname)
    target_include_directories(${target} PRIVATE src)
    target_link_libraries(${target} PRIVATE CommonLibSSE::CommonLibSSE nlohmann_json::nlohmann_json)
    target_compile_definitions(${target} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN SKSE_SUPPORT_XBYAK=0)
    set_target_properties(${target} PROPERTIES PREFIX "" OUTPUT_NAME ${outname})
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:${target}>"
            "${CMAKE_SOURCE_DIR}/output/$<TARGET_FILE_NAME:${target}>"
        COMMENT "Copying ${outname} to output/")
endfunction()

add_library(${PROJECT_NAME} SHARED ${HOST_SOURCES})
conduit_dll(${PROJECT_NAME} "Vahlok_Conduit")
target_compile_definitions(${PROJECT_NAME} PRIVATE CONDUIT_HOST=1)

add_library(Vahlok_ConduitLogic SHARED ${LOGIC_SOURCES})
conduit_dll(Vahlok_ConduitLogic "Vahlok_ConduitLogic")
target_link_libraries(Vahlok_ConduitLogic PRIVATE ZLIB::ZLIB)
target_compile_definitions(Vahlok_ConduitLogic PRIVATE CONDUIT_LOGIC=1)
target_link_libraries(Vahlok_ConduitLogic PRIVATE Microsoft::DirectXTK d3d11)
