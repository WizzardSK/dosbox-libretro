# DOSBox-X libretro core: make -C libretro [platform=...]

CORE_DIR := ..
TARGET_NAME := dosbox_x

ifeq ($(platform),)
platform = unix
ifneq ($(findstring MINGW,$(shell uname -s)),)
platform = win
else ifneq ($(findstring Darwin,$(shell uname -s)),)
platform = osx
endif
endif

LIBS :=
fpic := -fPIC

ifeq ($(platform), unix)
TARGET := $(TARGET_NAME)_libretro.so
SHARED := -shared -Wl,--version-script=link.T -Wl,--no-undefined
LIBS += -lpthread -lm
else ifeq ($(platform), osx)
TARGET := $(TARGET_NAME)_libretro.dylib
SHARED := -dynamiclib
else ifneq ($(findstring win,$(platform)),)
TARGET := $(TARGET_NAME)_libretro.dll
SHARED := -shared -static-libgcc -static-libstdc++ -Wl,--version-script=link.T
fpic :=
LIBS += -lwinmm -lws2_32 -lole32 -lgdi32
endif

include Makefile.common

DEFINES := -D__LIBRETRO__ -DHAVE_CONFIG_H -DRESDIR=\"\"
# libpng from vs/ is built without its NEON filter sources
DEFINES += -DPNG_ARM_NEON_OPT=0
ifeq ($(DEBUG),1)
OPT := -O0 -g
else
OPT := -O2 -DNDEBUG
endif

WARN := -w
CFLAGS += $(fpic) $(OPT) $(DEFINES) $(INCFLAGS) $(WARN)
CXXFLAGS += $(fpic) $(OPT) $(DEFINES) $(INCFLAGS) $(WARN) -std=gnu++14

OBJECTS := $(SOURCES_CXX:.cpp=.o) $(SOURCES_C:.c=.o)

all: $(TARGET)

$(TARGET): $(OBJECTS)
	$(CXX) $(fpic) $(SHARED) -o $@ $(OBJECTS) $(LDFLAGS) $(LIBS)

%.o: %.cpp
	$(CXX) $(CXXFLAGS) -c -o $@ $<

%.o: %.c
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	rm -f $(OBJECTS) $(TARGET)

.PHONY: all clean
