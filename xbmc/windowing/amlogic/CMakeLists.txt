set(SOURCES WinSystemAmlogic.cpp
            VideoSyncAML.cpp
            DolbyVisionAML.cpp
            GUIDialogAmlDisplayDeviceSettings.cpp
            GUIDialogAmlVS10Settings.cpp
            GUIDialogAmlProjectorCalc.cpp)

set(HEADERS WinSystemAmlogic.h
            VideoSyncAML.h
            DolbyVisionAML.h
            AmlVS10Options.h
            GUIDialogAmlDisplayDeviceSettings.h
            GUIDialogAmlVS10Settings.h
            GUIDialogAmlProjectorCalc.h)

if(OPENGLES_FOUND)
  list(APPEND SOURCES WinSystemAmlogicGLESContext.cpp)
  list(APPEND HEADERS WinSystemAmlogicGLESContext.h)
endif()

core_add_library(windowing_Amlogic)
