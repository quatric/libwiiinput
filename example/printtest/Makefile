# Printing test.  `make` builds boot.dol; tools/print_harness.py sends it to a
# Wii running the Homebrew Channel and collects its log.

ifeq ($(strip $(DEVKITPPC)),)
$(error "Please set DEVKITPPC in your environment. export DEVKITPPC=<path to>devkitPPC")
endif

PREFIX  := $(DEVKITPPC)/bin/powerpc-eabi-
CC      := $(PREFIX)gcc
LIBOGC  ?= $(DEVKITPRO)/libogc2/wii
LIB     := ../..

CFLAGS  := -O2 -Wall -Wextra -DGEKKO -DHW_RVL -mrvl -mcpu=750 -meabi -mhard-float \
           -I$(LIB)/include -I$(LIB)/source -I$(LIBOGC)/include $(EXTRA)
LDFLAGS := -mrvl -mcpu=750 -meabi -mhard-float -L$(LIBOGC)/lib

SRCS    := main.c libinput_printer.c libinput_printer_enc.c
OBJS    := $(addprefix build/,$(SRCS:.c=.o))

vpath %.c . $(LIB)/source

all: boot.dol

boot.dol: boot.elf
	$(DEVKITPRO)/tools/bin/elf2dol $< $@

boot.elf: $(OBJS)
	$(CC) $(LDFLAGS) $(OBJS) -logc -lm -o $@

build/%.o: %.c testpage.h $(wildcard $(LIB)/include/*.h $(LIB)/source/*.h)
	@mkdir -p build
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -rf build boot.elf boot.dol

.PHONY: all clean
