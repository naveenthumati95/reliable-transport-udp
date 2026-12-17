# make        build ./build/reliable
# make test   run the end-to-end suite (about 4 minutes)
# make asan   build ./build/reliable-asan with AddressSanitizer + UBSan
# make clean

CC     ?= cc
CFLAGS ?= -g -O2 -Wall -Wextra

BUILD := build
BIN   := $(BUILD)/reliable
ASAN  := $(BUILD)/reliable-asan

.PHONY: all test asan clean

all: $(BIN)

$(BUILD):
	mkdir -p $@

$(BUILD)/reliable.o: src/reliable.c lib/rlib.h | $(BUILD)
	$(CC) $(CFLAGS) -Ilib -c $< -o $@

# Provided library, kept unmodified, so its own warnings are silenced
$(BUILD)/rlib.o: lib/rlib.c lib/rlib.h | $(BUILD)
	$(CC) $(CFLAGS) -w -Ilib -c $< -o $@

$(BIN): $(BUILD)/reliable.o $(BUILD)/rlib.o
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

$(ASAN): src/reliable.c lib/rlib.c lib/rlib.h | $(BUILD)
	$(CC) -g -O1 -w -fsanitize=address,undefined -Ilib -o $@ src/reliable.c lib/rlib.c

asan: $(ASAN)

test: $(BIN)
	tests/run.sh $(BIN)

clean:
	rm -rf $(BUILD)
