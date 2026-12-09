ifeq ($(strip $(DEVKITPPC)),)
$(error "Please set DEVKITPPC in your environment.")
endif

include $(DEVKITPPC)/wii_rules

TARGET  := hermes_micro_smoke
CFLAGS  := -O2 -Wall -Wextra -std=c11 $(MACHDEP) -I$(LIBOGC_INC)
LDFLAGS := $(MACHDEP) -Wl,-Map,$(TARGET).map -L$(LIBOGC_LIB)
LIBS    := -logc -lm

.PHONY: all clean

all: $(TARGET).dol

$(TARGET).elf: main.o
	$(CC) $(LDFLAGS) -o $@ $^ $(LIBS)

main.o: main.c
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -f main.o $(TARGET).elf $(TARGET).dol $(TARGET).map
