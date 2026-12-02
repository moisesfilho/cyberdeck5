# Focused host harness for the non-destructive DRAIN of the real ESP_PLATFORM
# click injector TU. Each scenario runs in its own process because drain_pending
# publishes a sticky fence; a fresh process gives a fresh gate.
#
# Run from this directory: make test / make test-tsan.

CXX ?= g++
ROOT := ../../../..
INCLUDES := -I../click_injector_harness/shim -I$(ROOT)/components/cyberdeck/include
CXXFLAGS ?= -std=c++17 -Wall -Wextra -Werror -Wno-error=unused-function -fno-sanitize-recover=undefined -O1 -g -fno-omit-frame-pointer
SANITIZERS ?= -fsanitize=address,undefined
SRCS := test_click_injector_drain.cpp \
	$(ROOT)/components/cyberdeck/src/platform/display/cyberdeck_serial_click_injector.cpp \
	$(ROOT)/components/cyberdeck/src/apps/portal/cyberdeck_portal_click_gate.cpp
DEFS := -DESP_PLATFORM
BIN := click_injector_drain_bin
TSAN_BIN := click_injector_drain_tsan_bin

.PHONY: test test-tsan clean
test: $(BIN)
	./run_cases.sh $(BIN)

$(BIN): $(SRCS) ../click_injector_harness/shim/lvgl.h ../click_injector_harness/shim/bsp/esp-bsp.h ../click_injector_harness/shim/esp_timer.h ../click_injector_harness/shim/freertos/FreeRTOS.h ../click_injector_harness/shim/freertos/task.h Makefile run_cases.sh
	$(CXX) $(CXXFLAGS) $(SANITIZERS) $(DEFS) $(INCLUDES) $(SRCS) -pthread -o $@

test-tsan: $(TSAN_BIN)
	./run_cases.sh $(TSAN_BIN)

$(TSAN_BIN): $(SRCS) ../click_injector_harness/shim/lvgl.h ../click_injector_harness/shim/bsp/esp-bsp.h ../click_injector_harness/shim/esp_timer.h ../click_injector_harness/shim/freertos/FreeRTOS.h ../click_injector_harness/shim/freertos/task.h Makefile run_cases.sh
	$(CXX) $(CXXFLAGS) -fsanitize=thread $(DEFS) $(INCLUDES) $(SRCS) -pthread -o $@

clean:
	rm -f $(BIN) $(TSAN_BIN)
