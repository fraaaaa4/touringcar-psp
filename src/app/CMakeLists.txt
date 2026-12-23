# The PSP's program (main_psp.cpp) and its EBOOT.PBP.
if(PSP)
  add_executable(supra main_psp.cpp audio_psp.cpp input_psp.cpp)
  spe_target(supra)
  target_compile_definitions(supra PRIVATE SUPRA_PSP=1)
  target_link_libraries(supra PRIVATE
      spe_cd spe_core spe_game spe_gfx spe_host spe_sat spe_snd
      pspdebug pspgu pspgum pspaudio pspctrl pspdisplay pspge psprtc psppower)
  # The XMB's pictures, when there: xmb/ICON0.PNG (144 x 80), xmb/PIC1.PNG (480 x 272) and xmb/PIC0.PNG (310 x 180).
  set(_xmb)
  if(EXISTS "${CMAKE_SOURCE_DIR}/xmb/ICON0.PNG")
    list(APPEND _xmb ICON_PATH "${CMAKE_SOURCE_DIR}/xmb/ICON0.PNG")
  endif()
  if(EXISTS "${CMAKE_SOURCE_DIR}/xmb/PIC1.PNG")
    list(APPEND _xmb BACKGROUND_PATH "${CMAKE_SOURCE_DIR}/xmb/PIC1.PNG")
  endif()
  if(EXISTS "${CMAKE_SOURCE_DIR}/xmb/PIC0.PNG")
    list(APPEND _xmb PREVIEW_PATH "${CMAKE_SOURCE_DIR}/xmb/PIC0.PNG")
  endif()
  create_pbp_file(TARGET supra TITLE "Supra - Sega Touring Car Championship" ${_xmb})
  return()
endif()

# supra.exe: the disc tools and the boot check (main.cpp). It grows into the game's exe: bring the play/run loop, the
# presenter, the settings menu and the widescreen code from Stratos's src/app (docs/NEW_PORT.md, "The app layer").
# host_audio, host_window and input_script are here already and build.
# update_launch: the update check and updater at a start of `play` (Stratos D0008); the port calls it from its play.
# settings_menu.cpp, settings_font.cpp: the in-game settings menu (D0006), its font read from the disc.
add_library(spe_app_host STATIC audio_record.cpp host_audio.cpp host_window.cpp input_script.cpp update_launch.cpp
    settings_menu.cpp settings_font.cpp)
spe_target(spe_app_host)
# SDL3 (cmake/Sdl3.cmake): the window and gamepads, called from host_window.cpp only.
target_link_libraries(spe_app_host PUBLIC spe_cd spe_sat spe_host SDL3::SDL3-static winmm xaudio2 ole32)

# presenter.cpp: play's presenter; autodrive.cpp: play's race driver for checks (D0006).
# pairtest.cpp: run --pairtest, the logic rate's full tick against two half steps (D0007 check 3).
add_executable(supra main.cpp presenter.cpp autodrive.cpp widescreen.cpp pairtest.cpp supra.rc)  # supra.rc: the icon and the version block
spe_target(supra)
# Ninja does not see the resource compiler's includes: a new version in version.h or a redrawn icon (supra.ico, from
# tools/make_icon.py) must rebuild the resources.
set_source_files_properties(supra.rc PROPERTIES OBJECT_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/version.h;${CMAKE_CURRENT_SOURCE_DIR}/supra.ico")
target_link_libraries(supra PRIVATE spe_app_host spe_cd spe_core spe_game spe_gfx spe_host spe_sat)
