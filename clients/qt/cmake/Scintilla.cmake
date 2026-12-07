# Corresponds to COMPONENT_OBJS in the upstream Scintilla 5.6.9 Win32 makefile.
set(scintilla_root "${CMAKE_CURRENT_LIST_DIR}/../vendor/scintilla-5.6.9")
set(scintilla_core
    AutoComplete CallTip CaseConvert CaseFolder CellBuffer ChangeHistory
    CharacterCategoryMap CharacterType CharClassify ContractionState DBCS
    Decoration Document EditModel Editor EditView Geometry Indicator KeyMap
    LineMarker MarginView PerLine PositionCache RESearch RunStyles Selection
    Style UndoHistory UniConversion UniqueString ViewStyle XPM ScintillaBase)
set(scintilla_win32 HanjaDic PlatWin ListBox SurfaceGDI SurfaceD2D ScintillaWin)
set(scintilla_sources)
foreach(name IN LISTS scintilla_core)
    list(APPEND scintilla_sources "${scintilla_root}/src/${name}.cxx")
endforeach()
foreach(name IN LISTS scintilla_win32)
    list(APPEND scintilla_sources "${scintilla_root}/win32/${name}.cxx")
endforeach()
add_library(reid-scintilla STATIC ${scintilla_sources})
set_target_properties(reid-scintilla PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
target_include_directories(reid-scintilla SYSTEM PUBLIC "${scintilla_root}/include")
target_include_directories(reid-scintilla PRIVATE "${scintilla_root}/src")
target_compile_definitions(reid-scintilla PRIVATE NOMINMAX)
target_link_libraries(reid-scintilla PRIVATE gdi32 user32 imm32 ole32 uuid oleaut32 advapi32 comctl32)
