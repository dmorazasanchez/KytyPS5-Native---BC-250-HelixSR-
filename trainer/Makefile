CXX ?= c++
CXXFLAGS += -std=c++20 -O2 -Wall -Wextra -Werror -fPIC -pthread -Isdk -I../src
objects := build/actions.o build/spawn.o build/bridge.o build/local_guards.o build/probe.o
plugin := build/libkerosene_probe.so
tests := build/actions_test build/probe_test build/bridge_test build/integration_test
.PHONY: all check
all: $(plugin)
build:
	mkdir -p $@
build/%.o: %.cpp | build
	$(CXX) $(CXXFLAGS) -MMD -MP -c $< -o $@
$(plugin): $(objects) exports.map
	$(CXX) -shared -pthread -Wl,-z,defs,-z,relro,-z,now,--version-script=exports.map $(objects) -o $@
build/actions_test: build/actions_test.o build/bridge.o build/local_guards.o build/actions.o build/spawn.o
build/bridge_test: build/test.o build/bridge.o build/local_guards.o
build/probe_test: build/probe_test.o $(objects)
build/integration_test: build/integration_test.o
$(tests):
	$(CXX) -pthread $^ -ldl -o $@
check: all $(filter-out build/integration_test,$(tests))
	@test -n "$(ELF)" || (echo "Set ELF to your own supported local ELF"; exit 1)
	@set -e; for t in $(filter-out build/integration_test,$(tests)); do ./$$t "$(ELF)"; done
-include $(wildcard build/*.d)
