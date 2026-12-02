# Focused host harness for the real pure Wi-Fi listener registry TU.
CXX ?= g++
ROOT := ../../../..
INCLUDES := -Ishim -I$(ROOT)/components/cyberdeck/include
CXXFLAGS ?= -std=c++17 -Wall -Wextra -Werror -O1 -g -fno-omit-frame-pointer
SANITIZERS ?= -fsanitize=address,undefined
SRCS := test_wifi_listener_registry_harness.cpp \
	$(ROOT)/components/cyberdeck/src/apps/wifi/cyberdeck_wifi_state_listener_registry.cpp
BIN := wifi_listener_registry_harness_bin
TSAN_BIN := wifi_listener_registry_harness_tsan_bin

.PHONY: test test-tsan clean
test: $(BIN)
	./$(BIN)

$(BIN): $(SRCS) shim/apps/wifi/wifi_mgr.h Makefile
	$(CXX) $(CXXFLAGS) $(SANITIZERS) $(INCLUDES) $(SRCS) -pthread -o $@

test-tsan: $(TSAN_BIN)
	./$(TSAN_BIN)

$(TSAN_BIN): $(SRCS) shim/apps/wifi/wifi_mgr.h Makefile
	$(CXX) $(CXXFLAGS) -fsanitize=thread $(INCLUDES) $(SRCS) -pthread -o $@

clean:
	rm -f $(BIN) $(TSAN_BIN)
