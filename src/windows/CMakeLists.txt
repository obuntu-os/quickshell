find_package(Qt6 REQUIRED COMPONENTS Core Gui Qml Quick QuickControls2 QuickLayouts Network)

set(CMAKE_AUTOMOC ON)
qt_standard_project_setup(REQUIRES 6.6)

qt_add_executable(quickshell WIN32
	main_win.cpp
	qs_windows.h
	qs_windows.cpp
)

target_compile_definitions(quickshell PRIVATE
	WIN32_LEAN_AND_MEAN
	NOMINMAX
	UNICODE
	_UNICODE
	QUICKSHELL_WIN_VERSION="${PROJECT_VERSION}"
)

target_link_libraries(quickshell PRIVATE
	Qt6::Core
	Qt6::Gui
	Qt6::Qml
	Qt6::Quick
	Qt6::QuickControls2
	Qt6::QuickLayouts
	Qt6::Network
	user32
	gdi32
	shell32
	dwmapi
	ole32
	uuid
	wlanapi
	iphlpapi
	ws2_32
	advapi32
	psapi
	powrprof
	pdh
	wtsapi32
)

# Provide `qs.exe` alias matching Obuntu Linux (`qs -p /usr/share/obuntu/quickshell/shell.qml ...`)
add_custom_command(TARGET quickshell POST_BUILD
	COMMAND ${CMAKE_COMMAND} -E copy_if_different
		$<TARGET_FILE:quickshell>
		$<TARGET_FILE_DIR:quickshell>/qs.exe
)

install(TARGETS quickshell RUNTIME DESTINATION bin)
