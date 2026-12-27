if(NINTENDO_SWITCH2)
	# no faults to handle, the code caches from libounce's Jit
	target_sources(${PROJECT_NAME} PRIVATE
		../switch2/libounce_vmem.cpp
		stubs.c
		nswitch.h
		ucontext.h
		directory.cpp)
else()
target_sources(${PROJECT_NAME} PRIVATE
		libnx_vmem.cpp
		stubs.c
		context_switch.S
		nswitch.h
		ucontext.h
		directory.cpp)
endif()
if(NOT LIBRETRO)
	target_sources(${PROJECT_NAME} PRIVATE
		i18n.cpp
		keyboard.cpp
		switch_gamepad.h
		switch_main.cpp)
endif()