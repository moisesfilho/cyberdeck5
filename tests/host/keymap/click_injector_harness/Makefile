# Focused host harness for the real ESP_PLATFORM click injector TU.
# Run from this directory: make clean test  (or make test-tsan).

CXX ?= g++
ROOT := ../../../..
INCLUDES := -Ishim -I$(ROOT)/components/cyberdeck/include
CXXFLAGS ?= -std=c++17 -Wall -Wextra -Werror -Wno-error=unused-function -fno-sanitize-recover=undefined -O1 -g -fno-omit-frame-pointer
SANITIZERS ?= -fsanitize=address,undefined
SRCS := test_click_injector_harness.cpp \
	$(ROOT)/components/cyberdeck/src/platform/display/cyberdeck_serial_click_injector.cpp \
	$(ROOT)/components/cyberdeck/src/apps/portal/cyberdeck_portal_click_gate.cpp
DEFS := -DESP_PLATFORM
BIN := click_injector_harness_bin
TSAN_BIN := click_injector_harness_tsan_bin

.PHONY: test test-tsan clean
test: $(BIN)
	./$(BIN)

$(BIN): $(SRCS) shim/lvgl.h shim/bsp/esp-bsp.h shim/esp_timer.h shim/freertos/FreeRTOS.h shim/freertos/task.h Makefile
	$(CXX) $(CXXFLAGS) $(SANITIZERS) $(DEFS) $(INCLUDES) $(SRCS) -pthread -o $@

test-tsan: $(TSAN_BIN)
	./$(TSAN_BIN)

$(TSAN_BIN): $(SRCS) shim/lvgl.h shim/bsp/esp-bsp.h shim/esp_timer.h shim/freertos/FreeRTOS.h shim/freertos/task.h Makefile
	$(CXX) $(CXXFLAGS) -fsanitize=thread $(DEFS) $(INCLUDES) $(SRCS) -pthread -o $@

clean:
	rm -f $(BIN) $(TSAN_BIN)
