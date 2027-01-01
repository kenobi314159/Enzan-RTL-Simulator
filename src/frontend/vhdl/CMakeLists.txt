# SPDX-License-Identifier: GPL-3.0-or-later

enzan_add_component(
  frontend_vhdl
  SOURCES BodyTranslator.cpp Folder.cpp Intrinsics.cpp NvcAnalysis.cpp Slices.cpp SourceOrder.cpp
          Strings.cpp Textio.cpp Translator.cpp Types.cpp VhdlFrontend.cpp
  HEADERS BodyTranslator.h Folder.h NvcAnalysis.h NvcApi.h SourceOrder.h Translator.h Types.h
          VhdlFrontend.h
  DEPENDS enzan::common enzan::eir
  PRIVATE_DEPENDS enzan::nvc)
