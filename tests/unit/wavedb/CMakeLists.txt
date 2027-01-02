# SPDX-License-Identifier: GPL-3.0-or-later

enzan_add_unit_test(
  wavedb
  SOURCES ChangeIndexTests.cpp FstWriterTests.cpp VcdWriterTests.cpp WaveformDatabaseTests.cpp
          WaveformRecorderTests.cpp WaveformWriterTests.cpp
  DEPENDS enzan::wavedb)
