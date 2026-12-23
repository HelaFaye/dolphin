# AllTheFish SP2 conformance guest. Needs devkitPPC and libogc (the devkitpro/devkitppc image).
DEVKITPRO ?= /opt/devkitpro
CC := $(DEVKITPRO)/devkitPPC/bin/powerpc-eabi-gcc
ELF2DOL := $(DEVKITPRO)/tools/bin/elf2dol
CFLAGS := -O2 -Wall -Wextra -Werror -mogc -mcpu=750 -meabi -mhard-float -I$(DEVKITPRO)/libogc/include
LDFLAGS := -mogc -mcpu=750 -meabi -mhard-float -L$(DEVKITPRO)/libogc/lib/cube

all: sp2test.dol

# A guest that expects the wrong payload: the run must fail with it
negative: sp2test-negative.dol

sp2test-negative.elf: main.c
	$(CC) $(CFLAGS) -DATF_NEGATIVE_TEST $< -o $@ $(LDFLAGS) -logc -lm

sp2test-negative.dol: sp2test-negative.elf
	$(ELF2DOL) $< $@

sp2test.elf: main.c
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS) -logc -lm

sp2test.dol: sp2test.elf
	$(ELF2DOL) $< $@

clean:
	rm -f sp2test.elf sp2test.dol sp2test-negative.elf sp2test-negative.dol
