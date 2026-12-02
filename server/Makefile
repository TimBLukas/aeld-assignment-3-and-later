$(info CC=$(CC))
USE_AESD_CHAR_DEVICE ?= 1
CFLAGS  ?= -Wall -Wextra -Werror -g
CFLAGS += -DUSE_AESD_CHAR_DEVICE=$(USE_AESD_CHAR_DEVICE)
LDFLAGS ?=

TARGET  := aesdsocket
SRC     := aesdsocket.c
 
.PHONY: all default clean

 
all: $(TARGET)
 
default: $(TARGET)
 
$(TARGET): $(SRC)
	$(CC) $(CFLAGS) $(INCLUDES) $^ -o $@ $(LDFLAGS)
 
clean:
	rm -f $(TARGET) *.o
 

