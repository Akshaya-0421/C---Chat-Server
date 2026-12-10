CC      ?= gcc
CFLAGS  ?= -std=gnu11 -O2 -g -Wall -Wextra -Wpedantic -pthread
BUILD   := build

.PHONY: all test sanitize test-sanitize clean

all: $(BUILD)/chat_server $(BUILD)/chat_client

$(BUILD)/chat_server: src/server.c | $(BUILD)
	$(CC) $(CFLAGS) -o $@ $<

$(BUILD)/chat_client: src/client.c | $(BUILD)
	$(CC) $(CFLAGS) -o $@ $<

$(BUILD):
	mkdir -p $(BUILD)

test: all
	SERVER_BIN=$(BUILD)/chat_server python3 -m unittest discover -s tests -v

# Build with AddressSanitizer + UndefinedBehaviorSanitizer to catch memory bugs.
sanitize: | $(BUILD)
	$(CC) -std=gnu11 -O1 -g -Wall -Wextra -pthread -fsanitize=address,undefined -fno-omit-frame-pointer -o $(BUILD)/chat_server_asan src/server.c

test-sanitize: sanitize
	SERVER_BIN=$(BUILD)/chat_server_asan python3 -m unittest discover -s tests -v

clean:
	rm -rf $(BUILD)
