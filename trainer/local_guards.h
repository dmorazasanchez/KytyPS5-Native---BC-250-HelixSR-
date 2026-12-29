#pragma once
#include "bridge.h"
#include <vector>
namespace LocalGuards {
struct Row {
    uint64_t id;
    uint32_t rva, guard, cold;
    uint8_t len;
    uint8_t guard_bytes[20], cold_bytes[10];
};
bool Generate(uint64_t base, uint64_t size, kk_read_fn source, void* context, std::vector<Row>& out);
}
