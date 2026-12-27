#pragma once
/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <algorithm>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <span>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include <rex/assert.h>
#include <rex/filesystem.h>
#include <rex/graphics/pipeline/shader/restore.h>
#include <rex/graphics/pipeline/shader/shader.h>
#include <rex/graphics/pipeline/shader/storage_seed.h>
#include <rex/graphics/xenos.h>
#include <rex/hash.h>
#include <rex/logging.h>
#include <rex/memory/utils.h>
#include <rex/platform.h>
#include <rex/thread.h>
#include <rex/types.h>

namespace rex::graphics {

// Shader storage file format (.xsh) - shared between D3D12 and Vulkan backends.
// Stores guest shader microcode (Xbox 360 bytecode) for persistent caching.

// File magic: 'XESH'
constexpr uint32_t kShaderStorageMagic = 0x48534558;

// Header for each stored shader entry.
REXPACKEDSTRUCT(ShaderStoredHeader, {
  uint64_t ucode_data_hash;

  uint32_t ucode_dword_count : 31;
  xenos::ShaderType type : 1;

  // Increment when the format changes in an incompatible way.
  static constexpr uint32_t kVersion = 0x20201219;
});

// Pipeline storage file format (.xpso) - API-specific but with shared header.
// File magic: 'XEPS'
constexpr uint32_t kPipelineStorageMagic = 0x53504558;

// Both versions increase independently. A change to either must invalidate
// persisted descriptions, even when the other version is larger. The versions
// use 0xYYYYMMDD dates, whose sum fits in a uint32_t.
constexpr uint32_t CombinePipelineStorageVersions(uint32_t description_version,
                                                  uint32_t modification_version) {
  return description_version + modification_version;
}

// Storage directory structure:
//   <cache_root>/shaders/
//     shareable/           - Files shared between different machines/drivers
//       {TITLE_ID}.xsh     - Shader microcode (shared between D3D12/Vulkan)
//       {TITLE_ID}.*.xpso  - Pipeline descriptions (API-specific)
//     local/               - Files specific to this machine/driver
//       {TITLE_ID}.*.bin   - Driver-specific pipeline cache

inline std::filesystem::path GetShaderStorageRoot(const std::filesystem::path& cache_root) {
  return cache_root / "shaders";
}

inline std::filesystem::path GetShaderStorageShareableRoot(
    const std::filesystem::path& cache_root) {
  return GetShaderStorageRoot(cache_root) / "shareable";
}

inline std::filesystem::path GetShaderStorageLocalRoot(const std::filesystem::path& cache_root) {
  return GetShaderStorageRoot(cache_root) / "local";
}

inline std::filesystem::path GetShaderStorageFilePath(const std::filesystem::path& cache_root,
                                                      uint32_t title_id) {
  return GetShaderStorageShareableRoot(cache_root) / fmt::format("{:08X}.xsh", title_id);
}

// Ensures shader storage directories exist. Returns true on success.
inline bool EnsureShaderStorageDirectoriesExist(const std::filesystem::path& cache_root) {
  std::error_code error_code;
  auto shareable_root = GetShaderStorageShareableRoot(cache_root);
  if (!std::filesystem::exists(shareable_root)) {
    if (!std::filesystem::create_directories(shareable_root, error_code)) {
      REXGPU_ERROR(
          "Failed to create shader storage directory, persistent shader "
          "storage will be disabled: {}",
          rex::path_to_utf8(shareable_root));
      return false;
    }
  }
  return true;
}

// File header for shader storage (.xsh).
REXPACKEDSTRUCT(ShaderStorageFileHeader, {
  uint32_t magic;
  uint32_t version_swapped;
});

// Validates the shader storage file header. Returns true if valid.
inline bool ValidateShaderStorageHeader(FILE* file, ShaderStorageFileHeader& header_out) {
  if (!fread(&header_out, sizeof(header_out), 1, file)) {
    return false;
  }
  return header_out.magic == kShaderStorageMagic &&
         rex::byte_swap(header_out.version_swapped) == ShaderStoredHeader::kVersion;
}

// Writes a new shader storage file header.
inline bool WriteShaderStorageHeader(FILE* file) {
  ShaderStorageFileHeader header;
  header.magic = kShaderStorageMagic;
  header.version_swapped = rex::byte_swap(ShaderStoredHeader::kVersion);
  return fwrite(&header, sizeof(header), 1, file) == 1;
}

// Reads shader entries from storage file and calls the callback for each.
// Returns the number of valid bytes read (for truncation on corruption).
// The callback signature is: bool(xenos::ShaderType type,
//                                  const uint32_t* ucode_dwords,
//                                  uint32_t ucode_dword_count,
//                                  uint64_t ucode_data_hash)
// Callback should return true to continue reading, false to stop.
template <typename Callback>
inline uint64_t ReadShaderEntries(FILE* file, Callback&& callback) {
  uint64_t valid_bytes = sizeof(ShaderStorageFileHeader);

  ShaderStoredHeader shader_header;
  std::vector<uint32_t> ucode_dwords;
  ucode_dwords.reserve(0xFFFF);

  // A damaged entry header may claim up to 2^31 dwords: never allocate more
  // than the file still holds (an 8 GB allocation would fail at every start of
  // the title until the storage is deleted).
  int64_t file_offset = rex::filesystem::Tell(file);
  rex::filesystem::Seek(file, 0, SEEK_END);
  int64_t file_end = rex::filesystem::Tell(file);
  rex::filesystem::Seek(file, file_offset, SEEK_SET);

  while (true) {
    if (!fread(&shader_header, sizeof(shader_header), 1, file)) {
      break;
    }
    file_offset += sizeof(shader_header);
    size_t ucode_byte_count = shader_header.ucode_dword_count * sizeof(uint32_t);
    if (int64_t(ucode_byte_count) > file_end - file_offset) {
      break;
    }
    file_offset += ucode_byte_count;
    ucode_dwords.resize(shader_header.ucode_dword_count);
    if (shader_header.ucode_dword_count && !fread(ucode_dwords.data(), ucode_byte_count, 1, file)) {
      break;
    }
    uint64_t ucode_data_hash = XXH3_64bits(ucode_dwords.data(), ucode_byte_count);
    if (shader_header.ucode_data_hash != ucode_data_hash) {
      // Validation failed - corrupted entry.
      break;
    }
    valid_bytes += sizeof(shader_header) + ucode_byte_count;

    if (!callback(shader_header.type, ucode_dwords.data(), shader_header.ucode_dword_count,
                  ucode_data_hash)) {
      break;
    }
  }

  return valid_bytes;
}

// File header for pipeline storage (.xpso).
REXPACKEDSTRUCT(PipelineStorageFileHeader, {
  uint32_t magic;
  uint32_t magic_api;
  uint32_t version_swapped;
});

// Template class for shader and pipeline storage management.
// TPipelineStoredDescription is the API-specific pipeline description type.
template <typename TPipelineStoredDescription>
class ShaderStorageWriter {
 public:
  // Configuration for pipeline storage files.
  struct PipelineStorageConfig {
    std::string file_suffix;  // e.g., ".fsi.vk.xpso" or ".rov.d3d12.xpso"
    uint32_t api_magic;       // e.g., 'VKPS' or 'DXRO'
    uint32_t version;         // Pipeline description version
    // Older versions with the very same records: a file of one of them is kept
    // and becomes this version's.
    std::vector<uint32_t> compatible_versions = {};
  };

  // Callback for loading a shader from ucode data.
  // Return true to continue reading, false to stop.
  using ShaderLoadCallback =
      std::function<bool(xenos::ShaderType type, const uint32_t* ucode_dwords,
                         uint32_t ucode_dword_count, uint64_t ucode_data_hash)>;

  // Callback for translating shaders. Called with the set of
  // (ucode_hash, modification) pairs that need translation.
  // Implementation should handle parallel translation internally.
  using TranslateCallback =
      std::function<void(const std::set<std::pair<uint64_t, uint64_t>>& translations_needed)>;

  ShaderStorageWriter() = default;
  ~ShaderStorageWriter() { ShutdownShaderStorage(); }

  // Non-copyable.
  ShaderStorageWriter(const ShaderStorageWriter&) = delete;
  ShaderStorageWriter& operator=(const ShaderStorageWriter&) = delete;

  // Opens files, loads shaders, triggers translation, starts write thread.
  // Caller must call ShutdownShaderStorage() first if re-initializing.
  bool InitializeShaderStorage(const std::filesystem::path& cache_root, uint32_t title_id,
                               const PipelineStorageConfig& pipeline_config,
                               ShaderLoadCallback load_shader, TranslateCallback translate_shaders,
                               std::vector<TPipelineStoredDescription>& pipeline_descriptions_out) {
    cache_root_ = cache_root;
    title_id_ = title_id;
    pipeline_storage_invalidated_ = false;

    if (!EnsureShaderStorageDirectoriesExist(cache_root)) {
      return false;
    }

    auto shader_storage_shareable_root = GetShaderStorageShareableRoot(cache_root);
    ++storage_index_;

    // Open pipeline storage file.
    auto pipeline_storage_file_path =
        shader_storage_shareable_root /
        fmt::format("{:08X}{}", title_id, pipeline_config.file_suffix);
    {
      // The hash of a stored description covers the description, the rest of
      // the record.
      static_assert(sizeof(TPipelineStoredDescription) ==
                    sizeof(uint64_t) + sizeof(TPipelineStoredDescription::description));
      PipelineStorageFileHeader seed_header;
      seed_header.magic = kPipelineStorageMagic;
      seed_header.magic_api = pipeline_config.api_magic;
      seed_header.version_swapped = rex::byte_swap(pipeline_config.version);
      std::vector<uint32_t> compatible_versions_swapped;
      for (uint32_t version : pipeline_config.compatible_versions) {
        compatible_versions_swapped.push_back(rex::byte_swap(version));
      }
      // Check the player's version before a shipped cache can replace it.
      // The local driver cache also belongs to the old descriptions.
      bool compatible = false;
      if (FILE* previous = rex::filesystem::OpenFile(pipeline_storage_file_path, "rb")) {
        PipelineStorageFileHeader previous_header;
        const bool same_format =
            fread(&previous_header, sizeof(previous_header), 1, previous) == 1 &&
            previous_header.magic == seed_header.magic &&
            previous_header.magic_api == seed_header.magic_api;
        const bool same_version =
            same_format && previous_header.version_swapped == seed_header.version_swapped;
        const uint32_t previous_version_swapped =
            same_format ? uint32_t(previous_header.version_swapped) : 0;
        compatible = same_format && !same_version &&
                     std::find(compatible_versions_swapped.begin(),
                               compatible_versions_swapped.end(),
                               previous_version_swapped) != compatible_versions_swapped.end();
        pipeline_storage_invalidated_ = !same_version && !compatible;
        fclose(previous);
      }
      if (compatible) {
        // Only the header differs. If it can't be written, the file is dropped
        // below as another version's.
        if (FILE* previous = rex::filesystem::OpenFile(pipeline_storage_file_path, "r+b")) {
          const bool written = fwrite(&seed_header, sizeof(seed_header), 1, previous) == 1;
          if (fclose(previous) == 0 && written) {
            REXGPU_INFO("Pipeline storage of an older version with the same records kept: {}",
                        rex::path_to_utf8(pipeline_storage_file_path.filename()));
          }
        }
      }
      SeedFromShippedShaderCache(
          pipeline_storage_file_path,
          {std::span(reinterpret_cast<const uint8_t*>(&seed_header), sizeof(seed_header)),
           sizeof(TPipelineStoredDescription), compatible_versions_swapped});
    }
    pipeline_storage_file_ = rex::filesystem::OpenFile(pipeline_storage_file_path, "a+b");
    if (!pipeline_storage_file_) {
      REXGPU_ERROR(
          "Failed to open the pipeline storage file for writing, persistent "
          "shader storage will be disabled: {}",
          rex::path_to_utf8(pipeline_storage_file_path));
      return false;
    }

    // Read pipeline descriptions.
    const uint32_t pipeline_storage_version_swapped = rex::byte_swap(pipeline_config.version);
    PipelineStorageFileHeader pipeline_header;
    const bool pipeline_header_read =
        fread(&pipeline_header, sizeof(pipeline_header), 1, pipeline_storage_file_) == 1;
    // A header that is there but not this version's: the descriptions are
    // dropped below, and the driver's cache built from them is stale too.
    if (pipeline_header_read && pipeline_header.magic == kPipelineStorageMagic &&
        pipeline_header.magic_api == pipeline_config.api_magic &&
        pipeline_header.version_swapped == pipeline_storage_version_swapped) {
      // Valid header, read pipeline descriptions.
      rex::filesystem::Seek(pipeline_storage_file_, 0, SEEK_END);
      int64_t pipeline_storage_told_end = rex::filesystem::Tell(pipeline_storage_file_);
      size_t pipeline_storage_told_count =
          size_t(pipeline_storage_told_end >= int64_t(sizeof(pipeline_header))
                     ? (uint64_t(pipeline_storage_told_end) - sizeof(pipeline_header)) /
                           sizeof(TPipelineStoredDescription)
                     : 0);
      if (pipeline_storage_told_count) {
        rex::filesystem::Seek(pipeline_storage_file_, int64_t(sizeof(pipeline_header)), SEEK_SET);
        pipeline_descriptions_out.resize(pipeline_storage_told_count);
        pipeline_descriptions_out.resize(
            fread(pipeline_descriptions_out.data(), sizeof(TPipelineStoredDescription),
                  pipeline_storage_told_count, pipeline_storage_file_));
        // Validate each description's hash.
        size_t valid_count = 0;
        for (size_t i = 0; i < pipeline_descriptions_out.size(); ++i) {
          const TPipelineStoredDescription& desc = pipeline_descriptions_out[i];
          if (XXH3_64bits(&desc.description, sizeof(desc.description)) != desc.description_hash) {
            break;
          }
          ++valid_count;
        }
        pipeline_descriptions_out.resize(valid_count);
      }
      // Truncate to last valid description.
      rex::filesystem::TruncateStdioFile(
          pipeline_storage_file_,
          uint64_t(sizeof(pipeline_header) +
                   sizeof(TPipelineStoredDescription) * pipeline_descriptions_out.size()));
      // The stream was last read from; ISO C requires a positioning call
      // before it is written to (the storage writer appends from now on).
      rex::filesystem::Seek(pipeline_storage_file_, 0, SEEK_END);
    } else {
      pipeline_storage_invalidated_ |= pipeline_header_read;
      // Write new header.
      rex::filesystem::TruncateStdioFile(pipeline_storage_file_, 0);
      pipeline_header.magic = kPipelineStorageMagic;
      pipeline_header.magic_api = pipeline_config.api_magic;
      pipeline_header.version_swapped = pipeline_storage_version_swapped;
      if (fwrite(&pipeline_header, sizeof(pipeline_header), 1, pipeline_storage_file_) != 1) {
        REXGPU_ERROR("Failed to write pipeline storage header");
        fclose(pipeline_storage_file_);
        pipeline_storage_file_ = nullptr;
        return false;
      }
    }

    // Open shader storage file.
    auto shader_storage_file_path = GetShaderStorageFilePath(cache_root, title_id);
    {
      static_assert(sizeof(ShaderStoredHeader) == 12);
      ShaderStorageFileHeader seed_header;
      seed_header.magic = kShaderStorageMagic;
      seed_header.version_swapped = rex::byte_swap(ShaderStoredHeader::kVersion);
      const StorageFormat format{
          std::span(reinterpret_cast<const uint8_t*>(&seed_header), sizeof(seed_header)), 0};
      SeedFromShippedShaderCache(shader_storage_file_path, format);
      RestoreShadersFromGame(shader_storage_file_path, format);
    }
    shader_storage_file_ = rex::filesystem::OpenFile(shader_storage_file_path, "a+b");
    if (!shader_storage_file_) {
      REXGPU_ERROR(
          "Failed to open the guest shader storage file for writing, "
          "persistent shader storage will be disabled: {}",
          rex::path_to_utf8(shader_storage_file_path));
      fclose(pipeline_storage_file_);
      pipeline_storage_file_ = nullptr;
      return false;
    }

    // Load shaders from storage.
    size_t shaders_loaded = 0;
    ShaderStorageFileHeader shader_header;
    if (ValidateShaderStorageHeader(shader_storage_file_, shader_header)) {
      uint64_t shader_storage_valid_bytes = ReadShaderEntries(
          shader_storage_file_, [&](xenos::ShaderType type, const uint32_t* ucode_dwords,
                                    uint32_t ucode_dword_count, uint64_t ucode_data_hash) {
            if (load_shader(type, ucode_dwords, ucode_dword_count, ucode_data_hash)) {
              ++shaders_loaded;
              return true;
            }
            return false;
          });
      rex::filesystem::TruncateStdioFile(shader_storage_file_, shader_storage_valid_bytes);
      // Same as for the pipeline storage: switch the stream from reading to
      // writing with a positioning call.
      rex::filesystem::Seek(shader_storage_file_, 0, SEEK_END);
    } else {
      // Write new header.
      rex::filesystem::TruncateStdioFile(shader_storage_file_, 0);
      if (!WriteShaderStorageHeader(shader_storage_file_)) {
        REXGPU_ERROR("Failed to write shader storage header");
        fclose(shader_storage_file_);
        shader_storage_file_ = nullptr;
        fclose(pipeline_storage_file_);
        pipeline_storage_file_ = nullptr;
        return false;
      }
    }
    REXGPU_INFO("Loaded {} shaders from storage", shaders_loaded);

    // Collect shader translations needed from pipeline descriptions.
    std::set<std::pair<uint64_t, uint64_t>> translations_needed;
    for (const TPipelineStoredDescription& desc : pipeline_descriptions_out) {
      translations_needed.emplace(desc.description.vertex_shader_hash,
                                  desc.description.vertex_shader_modification);
      if (desc.description.pixel_shader_hash) {
        translations_needed.emplace(desc.description.pixel_shader_hash,
                                    desc.description.pixel_shader_modification);
      }
    }
    REXGPU_INFO("Loaded {} pipeline descriptions, {} shader translations needed",
                pipeline_descriptions_out.size(), translations_needed.size());

    // Translate shaders (callback handles parallel translation).
    if (!translations_needed.empty() && translate_shaders) {
      translate_shaders(translations_needed);
    }

    // Start the write thread.
    storage_write_thread_shutdown_ = false;
    storage_write_thread_ = rex::thread::Thread::Create({}, [this]() { WriteThread(); });
    storage_write_thread_->set_name("Shader Storage Writer");

    return true;
  }

  // Shutdown storage: stops write thread, closes files.
  void ShutdownShaderStorage() {
    if (storage_write_thread_) {
      {
        std::lock_guard<std::mutex> lock(storage_write_request_lock_);
        storage_write_thread_shutdown_ = true;
      }
      storage_write_request_cond_.notify_one();
      rex::thread::Wait(storage_write_thread_.get(), false);
      storage_write_thread_.reset();
    }

    {
      std::lock_guard<std::mutex> lock(storage_write_request_lock_);
      storage_write_shader_queue_.clear();
      storage_write_pipeline_queue_.clear();
      storage_write_flush_shaders_ = false;
      storage_write_flush_pipelines_ = false;
    }

    if (pipeline_storage_file_) {
      fclose(pipeline_storage_file_);
      pipeline_storage_file_ = nullptr;
    }
    if (shader_storage_file_) {
      fclose(shader_storage_file_);
      shader_storage_file_ = nullptr;
    }

    cache_root_.clear();
    title_id_ = 0;
  }

  uint32_t storage_index() const { return storage_index_; }
  // The last InitializeShaderStorage found pipeline descriptions of another
  // version (or API) and dropped them; a new or empty file doesn't count.
  bool pipeline_storage_invalidated() const { return pipeline_storage_invalidated_; }
  FILE* shader_storage_file() const { return shader_storage_file_; }
  FILE* pipeline_storage_file() const { return pipeline_storage_file_; }
  bool is_active() const { return shader_storage_file_ != nullptr; }
  const std::filesystem::path& cache_root() const { return cache_root_; }
  uint32_t title_id() const { return title_id_; }

  void QueueShaderWrite(const Shader* shader) {
    if (!shader_storage_file_) {
      return;
    }
    {
      std::lock_guard<std::mutex> lock(storage_write_request_lock_);
      storage_write_shader_queue_.push_back(shader);
    }
    storage_write_request_cond_.notify_one();
  }

  void QueuePipelineWrite(const TPipelineStoredDescription& description) {
    if (!pipeline_storage_file_) {
      return;
    }
    {
      std::lock_guard<std::mutex> lock(storage_write_request_lock_);
      storage_write_pipeline_queue_.push_back(description);
    }
    storage_write_request_cond_.notify_one();
  }

  void RequestFlush(bool flush_shaders, bool flush_pipelines) {
    bool need_notify = false;
    {
      std::lock_guard<std::mutex> lock(storage_write_request_lock_);
      if (flush_shaders) {
        storage_write_flush_shaders_ = true;
        need_notify = true;
      }
      if (flush_pipelines) {
        storage_write_flush_pipelines_ = true;
        need_notify = true;
      }
    }
    if (need_notify) {
      storage_write_request_cond_.notify_one();
    }
  }

 private:
  void WriteThread() {
    ShaderStoredHeader shader_header;
    std::memset(&shader_header, 0, sizeof(shader_header));

    std::vector<uint32_t> ucode_guest_endian;
    ucode_guest_endian.reserve(0xFFFF);

    bool flush_shaders = false;
    bool flush_pipelines = false;

    while (true) {
      if (flush_shaders) {
        flush_shaders = false;
        assert_not_null(shader_storage_file_);
        fflush(shader_storage_file_);
      }
      if (flush_pipelines) {
        flush_pipelines = false;
        assert_not_null(pipeline_storage_file_);
        fflush(pipeline_storage_file_);
      }

      const Shader* shader = nullptr;
      TPipelineStoredDescription pipeline_description;
      bool write_pipeline = false;
      {
        std::unique_lock<std::mutex> lock(storage_write_request_lock_);
        // At shutdown, what is still queued is written first: the queues are
        // cleared after the thread ends, which lost the session's last shaders
        // and pipelines (the files are closed, and so flushed, after it).
        if (storage_write_thread_shutdown_ && storage_write_shader_queue_.empty() &&
            storage_write_pipeline_queue_.empty()) {
          return;
        }
        if (!storage_write_shader_queue_.empty()) {
          shader = storage_write_shader_queue_.front();
          storage_write_shader_queue_.pop_front();
        } else if (storage_write_flush_shaders_) {
          storage_write_flush_shaders_ = false;
          flush_shaders = true;
        }
        if (!storage_write_pipeline_queue_.empty()) {
          std::memcpy(&pipeline_description, &storage_write_pipeline_queue_.front(),
                      sizeof(pipeline_description));
          storage_write_pipeline_queue_.pop_front();
          write_pipeline = true;
        } else if (storage_write_flush_pipelines_) {
          storage_write_flush_pipelines_ = false;
          flush_pipelines = true;
        }
        if (!shader && !write_pipeline && !flush_shaders && !flush_pipelines) {
          storage_write_request_cond_.wait(lock);
          continue;
        }
      }

      if (shader) {
        shader_header.ucode_data_hash = shader->ucode_data_hash();
        shader_header.ucode_dword_count = shader->ucode_dword_count();
        shader_header.type = shader->type();
        assert_not_null(shader_storage_file_);
        if (fwrite(&shader_header, sizeof(shader_header), 1, shader_storage_file_) != 1) {
          REXGPU_ERROR("Failed to write shader header to storage");
        } else if (shader_header.ucode_dword_count) {
          ucode_guest_endian.resize(shader_header.ucode_dword_count);
          // Need to swap because the hash is calculated for the shader with
          // guest endianness.
          rex::memory::copy_and_swap(ucode_guest_endian.data(), shader->ucode_dwords(),
                                     shader_header.ucode_dword_count);
          if (fwrite(ucode_guest_endian.data(), shader_header.ucode_dword_count * sizeof(uint32_t),
                     1, shader_storage_file_) != 1) {
            REXGPU_ERROR("Failed to write shader ucode to storage");
          }
        }
      }

      if (write_pipeline) {
        assert_not_null(pipeline_storage_file_);
        if (fwrite(&pipeline_description, sizeof(pipeline_description), 1,
                   pipeline_storage_file_) != 1) {
          REXGPU_ERROR("Failed to write pipeline description to storage");
        }
      }
    }
  }

  std::filesystem::path cache_root_;
  uint32_t title_id_ = 0;
  uint32_t storage_index_ = 0;
  bool pipeline_storage_invalidated_ = false;

  FILE* shader_storage_file_ = nullptr;
  FILE* pipeline_storage_file_ = nullptr;

  std::unique_ptr<rex::thread::Thread> storage_write_thread_;
  std::mutex storage_write_request_lock_;
  std::condition_variable storage_write_request_cond_;
  std::deque<const Shader*> storage_write_shader_queue_;
  std::deque<TPipelineStoredDescription> storage_write_pipeline_queue_;
  bool storage_write_flush_shaders_ = false;
  bool storage_write_flush_pipelines_ = false;
  bool storage_write_thread_shutdown_ = false;
};

}  // namespace rex::graphics
