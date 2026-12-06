add_sources(libopenage
	presenter.cpp
	hud_qml_adapter.cpp
	sound_controller.cpp
)

add_subdirectory("viewmodel")

add_sources(libopenage MODULE
	multiplayer_client.cpp
	tests.cpp
)
