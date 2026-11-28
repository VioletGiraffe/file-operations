TEMPLATE = app
CONFIG += console
TARGET = transfer_benchmark

include(../../config.pri)

QT = core

# Keeps the host's LTO: the engine's copy is measured as the application builds it

DESTDIR     = $$PWD/../../../bin/$${OUTPUT_DIR}
OBJECTS_DIR = $$PWD/../../../build/$${OUTPUT_DIR}/$${TARGET}
MOC_DIR     = $$PWD/../../../build/$${OUTPUT_DIR}/$${TARGET}
UI_DIR      = $$PWD/../../../build/$${OUTPUT_DIR}/$${TARGET}
RCC_DIR     = $$PWD/../../../build/$${OUTPUT_DIR}/$${TARGET}

include(../../libraries/fileoperations.pri)

win*: LIBS += -lpsapi # GetPerformanceInfo where PSAPI_VERSION is 1

SOURCES += \
	main.cpp
