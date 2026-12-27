/**
 * @file        graphics/pipeline/shader/restore.cpp
 * @brief       Restoring a title's stored shaders from its own files
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/graphics/pipeline/shader/restore.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>

#include <rex/cvar.h>
#include <rex/filesystem/entry.h>
#include <rex/filesystem/file.h>
#include <rex/filesystem/vfs.h>
#include <rex/logging.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

REXCVAR_DEFINE_BOOL(shader_cache_restore, true, "GPU",
                    "At startup, take the shaders the shipped pipeline list needs from the "
                    "game's own files, where the title ships recipes for them")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

namespace rex::graphics {
namespace {

// More would mostly wait for the disc, each with a block in memory.
constexpr uint32_t kMaxThreads = 4;

bool ReadBlock(const ShaderRecipes& recipes, const GameDataBlock& block,
               const GameDataReader& read, std::vector<uint8_t>& packed,
               std::vector<uint8_t>& unpacked) {
  size_t packed_size = 0, unpacked_size = 0;
  for (const GameDataBlock::Part& part : block.parts) {
    packed_size += part.packed_size;
    unpacked_size += part.unpacked_size;
  }
  packed.resize(packed_size);
  unpacked.resize(unpacked_size);
  if (!read(recipes.files[block.file], block.offset, packed)) {
    return false;
  }
  std::span<const uint8_t> from = packed;
  std::span<uint8_t> to = unpacked;
  for (const GameDataBlock::Part& part : block.parts) {
    if (!UnpackGameData(block.packing, block.window_bits, from.first(part.packed_size),
                        to.first(part.unpacked_size))) {
      return false;
    }
    from = from.subspan(part.packed_size);
    to = to.subspan(part.unpacked_size);
  }
  return true;
}

// The record of the shader in the unpacked block; false if it isn't there.
bool AppendRecord(const ShaderRecipe& shader, std::span<const uint8_t> unpacked,
                  std::vector<uint8_t>& records) {
  const size_t size = size_t(shader.dword_count) * sizeof(uint32_t);
  if (shader.offset > unpacked.size() || size > unpacked.size() - shader.offset) {
    return false;
  }
  std::vector<uint32_t> ucode(shader.dword_count);
  std::memcpy(ucode.data(), unpacked.data() + shader.offset, size);
  if (!shader.Apply(ucode)) {
    return false;
  }
  const uint32_t type_and_count = shader.dword_count | uint32_t(shader.pixel) << 31;
  const size_t at = records.size();
  records.resize(at + 12 + size);
  std::memcpy(&records[at], &shader.hash, 8);
  std::memcpy(&records[at + 8], &type_and_count, 4);
  std::memcpy(&records[at + 12], ucode.data(), size);
  return true;
}

bool ReadFromTitle(system::KernelState& kernel_state, const GameDataFile& file, uint64_t offset,
                   std::span<uint8_t> out) {
  if (file.is_image()) {
    memory::Memory* memory = kernel_state.memory();
    if (offset > UINT32_MAX || out.size() > UINT32_MAX - offset ||
        memory->QueryRangeAccess(uint32_t(offset), uint32_t(out.size())) ==
            memory::PageAccess::kNoAccess) {
      return false;
    }
    std::memcpy(out.data(), memory->TranslateVirtual(uint32_t(offset)), out.size());
    return true;
  }
  filesystem::File* opened = nullptr;
  filesystem::FileAction action;
  if (XFAILED(kernel_state.file_system()->OpenFile(
          nullptr, "game:\\" + file.path, filesystem::FileDisposition::kOpen,
          filesystem::FileAccess::kGenericRead, false, true, &opened, &action))) {
    return false;
  }
  size_t read = 0;
  const bool succeeded = opened->entry()->size() == file.size &&
                         XSUCCEEDED(opened->ReadSync(out, size_t(offset), &read)) &&
                         read == out.size();
  opened->Destroy();
  return succeeded;
}

}  // namespace

RestoredShaders RestoreShaders(const ShaderRecipes& recipes,
                               const std::unordered_set<uint64_t>& stored,
                               const GameDataReader& read) {
  // By block, in the order of the files.
  std::map<uint32_t, std::vector<const ShaderRecipe*>> by_block;
  std::unordered_set<uint64_t> missing;
  for (const ShaderRecipe& shader : recipes.shaders) {
    if (shader.block && !stored.contains(shader.hash)) {
      by_block[*shader.block].push_back(&shader);
      missing.insert(shader.hash);
    }
  }
  RestoredShaders result;
  const std::vector<std::pair<uint32_t, std::vector<const ShaderRecipe*>>> work(by_block.begin(),
                                                                                by_block.end());
  if (work.empty()) {
    return result;
  }
  std::atomic<size_t> next{0};
  // Of `missing` and `result`.
  std::mutex mutex;
  auto restore = [&] {
    std::vector<uint8_t> packed, unpacked, record;
    for (size_t i; (i = next.fetch_add(1)) < work.size();) {
      std::vector<const ShaderRecipe*> shaders = work[i].second;
      {
        // Some may have been found in another place.
        std::lock_guard<std::mutex> lock(mutex);
        std::erase_if(shaders, [&](const ShaderRecipe* s) { return !missing.contains(s->hash); });
      }
      if (shaders.empty() ||
          !ReadBlock(recipes, recipes.blocks[work[i].first], read, packed, unpacked)) {
        continue;
      }
      for (const ShaderRecipe* shader : shaders) {
        record.clear();
        if (!AppendRecord(*shader, unpacked, record)) {
          continue;
        }
        std::lock_guard<std::mutex> lock(mutex);
        if (missing.erase(shader->hash)) {
          result.records.insert(result.records.end(), record.begin(), record.end());
          ++result.restored;
        }
      }
    }
  };
  std::vector<std::thread> threads;
  const size_t thread_count = std::min<size_t>(
      {kMaxThreads, std::max(1u, std::thread::hardware_concurrency()), work.size()});
  for (size_t i = 1; i < thread_count; ++i) {
    threads.emplace_back(restore);
  }
  restore();
  for (std::thread& thread : threads) {
    thread.join();
  }
  result.failed = missing.size();
  return result;
}

void RestoreShadersFromGame(const std::filesystem::path& user_file, const StorageFormat& format) {
  system::KernelState* kernel_state = system::kernel_state();
  if (!REXCVAR_GET(shader_cache_restore) || !kernel_state || !kernel_state->file_system()) {
    return;
  }
  const auto recipes = ShaderRecipes::Load(GetShippedRecipesPath(user_file));
  if (!recipes) {
    return;
  }
  const auto start = std::chrono::steady_clock::now();
  const RestoredShaders shaders =
      RestoreShaders(*recipes, ReadStorageHashes(user_file, format),
                     [&](const GameDataFile& file, uint64_t offset, std::span<uint8_t> out) {
                       return ReadFromTitle(*kernel_state, file, offset, out);
                     });
  if (shaders.failed) {
    REXGPU_WARN(
        "Shader recipes: {} shaders are not where the recipes say (another version of the game, "
        "or its files are missing)",
        shaders.failed);
  }
  if (!shaders.restored) {
    return;
  }
  std::vector<uint8_t> file(format.header.begin(), format.header.end());
  file.insert(file.end(), shaders.records.begin(), shaders.records.end());
  const SeedOutcome outcome = SeedStorageBytes(file, user_file, format);
  if (outcome.result == SeedResult::kFailed) {
    REXGPU_WARN("Shader recipes: {}", outcome.error);
    return;
  }
  REXGPU_INFO("Shader recipes: {} shaders restored from the game's files in {:.1f} s",
              outcome.added,
              std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
}

}  // namespace rex::graphics
