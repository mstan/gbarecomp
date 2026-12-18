// SPDX-License-Identifier: MIT
#pragma once
#include <cstdint>
#include <memory>
#include <vector>

struct RuntimeNativeProgram;
struct RuntimeMultibootClient;
using MultibootClient = std::shared_ptr<const RuntimeMultibootClient>;

// The host verifies the image against its compiled client before preparation.
// Selection runs on the same serialized execution thread as the guest slices.
MultibootClient runtime_prepare_multiboot_client(const RuntimeNativeProgram* program,
    std::vector<uint8_t> image, const char* verified_sha1);
void runtime_select_multiboot_client(const MultibootClient& client);
const std::vector<uint8_t>& runtime_multiboot_image(const MultibootClient& client);
