# Replay GamePad calibration against the motion code used by the libretro core.
SRC := ../../src
DEP := ../../dependencies
LRC := $(DEP)/libretro-common
CXX ?= g++
FLAGS := -O2 -g -DENABLE_VULKAN -DENABLE_LIBRETRO -DRETRO_CORE -DVK_NO_PROTOTYPES \
	-I$(SRC) -I$(SRC)/Cafe -I$(SRC)/gui/interface -I$(SRC)/Common -I$(SRC)/util -I$(SRC)/input -I$(SRC)/config \
	-I$(LRC)/include -I$(DEP)/Vulkan-Headers/include -I$(DEP)/boost-compat -I$(DEP)/fmt/include \
	-include $(SRC)/Common/precompiled.h
ifneq ($(SANITIZER),)
   FLAGS += -fsanitize=$(SANITIZER) -fno-sanitize=vptr -fno-omit-frame-pointer
endif
LIBS := -lpthread
ifneq (,$(findstring mingw,$(CXX)))
   LIBS := -static
   EXE := .exe
endif
gamepad_motion_test$(EXE): gamepad_motion_test.cpp $(wildcard $(SRC)/input/motion/*.h)
	$(CXX) $(FLAGS) -std=gnu++20 $< $(LIBS) -o $@

clean:
	rm -f gamepad_motion_test gamepad_motion_test.exe
