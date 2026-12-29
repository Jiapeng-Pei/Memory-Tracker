CC       ?= gcc
CXX      ?= g++
CFLAGS   ?= -O2 -g
CXXFLAGS ?= -O0 -g
BUILD    := build
LIB      := $(BUILD)/libmemtrack.so

.PHONY: all demo test clean

all: $(LIB)

$(BUILD):
	mkdir -p $@

$(LIB): src/memtrack.c | $(BUILD)
	$(CC) $(CFLAGS) -std=gnu11 -Wall -Wextra -fPIC -shared -fvisibility=hidden \
		-fno-builtin -pthread -o $@ $< -ldl

# -rdynamic lets the tracker print function names of the program itself.
$(BUILD)/leak_demo: examples/leak_demo.cpp | $(BUILD)
	$(CXX) $(CXXFLAGS) -rdynamic -o $@ $<

$(BUILD)/cases: tests/cases.c | $(BUILD)
	$(CC) -O0 -g -std=gnu11 -Wall -Wextra -fno-builtin -rdynamic -pthread -o $@ $<

demo: $(LIB) $(BUILD)/leak_demo
	cd $(BUILD) && LEAK_EXPIRE=1000 LD_PRELOAD=./libmemtrack.so ./leak_demo
	@echo "--- $(BUILD)/mem_info.log"
	@cat $(BUILD)/mem_info.log
	@echo "--- $(BUILD)/handle_info.log"
	@cat $(BUILD)/handle_info.log

test: $(LIB) $(BUILD)/cases
	bash tests/run_tests.sh $(LIB) $(BUILD)/cases

clean:
	rm -rf $(BUILD)
