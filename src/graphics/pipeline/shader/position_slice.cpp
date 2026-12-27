// Copyright (c) 2026 ReXGlue fork contributors. BSD-3-Clause.
// Shader::GatherPositionSlice: the expressions a vertex shader computes its
// position with, as a hash independent of register allocation.

#include <array>
#include <cstring>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <rex/graphics/pipeline/shader/shader.h>
#include <rex/hash.h>

namespace rex::graphics {
using namespace ucode;

namespace {

// Node kinds. A node's value is the hash of its kind, parameters and child
// values, so equal values are equal expressions (64-bit collisions aside).
enum class Kind : uint64_t {
  kInitial = 1,
  kVertexIndex,
  kUnwritten,
  kConstant,
  kFloatConstant,
  kFloatConstantRelative,
  kBoolConstant,
  kPredicateTest,
  kAnd,
  kSelect,
  kAbs,
  kNegate,
  kClamp,
  kVector,
  kVectorState,
  kScalar,
  kScalarState,
  kFetchAddress,
  kFetchData,
  kOpaque,
  kRoot,
};

class Slicer {
 public:
  Slicer(uint64_t ucode_hash, const std::vector<uint32_t>& ucode,
         const std::vector<uint8_t>& rounding_sensitive)
      : ucode_hash_(ucode_hash), ucode_(ucode), rounding_sensitive_(rounding_sensitive) {
    for (uint32_t r = 0; r < xenos::kMaxShaderTempRegisters; ++r) {
      for (uint32_t c = 0; c < 4; ++c) {
        registers_[r][c] = Make(Kind::kInitial, {r, c}, {});
      }
    }
    // The vertex shader starts with the vertex index in r0.x.
    registers_[0][0] = Make(Kind::kVertexIndex, {}, {});
    p0_ = Make(Kind::kInitial, {1000}, {});
    a0_ = Make(Kind::kInitial, {1001}, {});
    ps_ = Make(Kind::kInitial, {1002}, {});
    fetch_address_ = Make(Kind::kInitial, {1003}, {});
    for (uint32_t c = 0; c < 4; ++c) {
      position_[c] = Make(Kind::kUnwritten, {0, c}, {});
    }
    for (uint32_t c = 0; c < 3; ++c) {
      misc_[c] = Make(Kind::kUnwritten, {1, c}, {});
    }
    std::memset(&previous_vfetch_full_, 0, sizeof(previous_vfetch_full_));
  }

  bool Run(uint32_t cf_pair_index_bound) {
    bool conditional_end = false;
    for (uint32_t i = 0; i < cf_pair_index_bound && valid_; ++i) {
      ControlFlowInstruction cf_ab[2];
      UnpackControlFlowInstructions(ucode_.data() + i * 3, cf_ab);
      for (uint32_t j = 0; j < 2 && valid_; ++j) {
        const ControlFlowInstruction& cf = cf_ab[j];
        const uint32_t cf_index = i * 2 + j;
        ParsedExecInstruction exec;
        switch (cf.opcode()) {
          case ControlFlowOpcode::kNop:
          case ControlFlowOpcode::kAlloc:
          case ControlFlowOpcode::kMarkVsFetchDone:
            continue;
          case ControlFlowOpcode::kExec:
          case ControlFlowOpcode::kExecEnd:
            ParseControlFlowExec(cf.exec, cf_index, exec);
            break;
          case ControlFlowOpcode::kCondExec:
          case ControlFlowOpcode::kCondExecEnd:
          case ControlFlowOpcode::kCondExecPredClean:
          case ControlFlowOpcode::kCondExecPredCleanEnd:
            ParseControlFlowCondExec(cf.cond_exec, cf_index, exec);
            break;
          default:
            // Predicated execs may run for a whole subgroup (votes), loops,
            // calls and jumps aren't followed.
            return false;
        }
        if (exec.instruction_count && conditional_end) {
          // Runs only if an earlier conditional end didn't.
          return false;
        }
        exec_condition_ = exec.type == ParsedExecInstruction::Type::kConditional
                              ? Make(Kind::kBoolConstant,
                                     {exec.bool_constant_index, uint64_t(exec.condition)}, {},
                                     exec.bool_constant_index)
                              : 0;
        RunExec(exec);
        if (exec.is_end) {
          if (exec.type == ParsedExecInstruction::Type::kUnconditional) {
            return valid_;
          }
          conditional_end = true;
        }
      }
    }
    return valid_;
  }

  // The slice: the hash and the constants read, false if an opaque value
  // reaches the position.
  bool Finish(uint32_t misc_written, Shader::PositionSlice& slice) {
    const uint64_t root =
        Make(Kind::kRoot, {misc_written},
             {position_[0], position_[1], position_[2], position_[3], misc_[0], misc_[1], misc_[2]});
    std::vector<uint64_t> stack{root};
    std::unordered_set<uint64_t> visited{root};
    while (!stack.empty()) {
      const Node& node = nodes_[ids_.at(stack.back())];
      stack.pop_back();
      switch (node.kind) {
        case Kind::kOpaque:
          return false;
        case Kind::kFloatConstant:
          slice.float_bitmap[node.index >> 6] |= uint64_t(1) << (node.index & 63);
          break;
        case Kind::kFloatConstantRelative:
          slice.float_dynamic_addressing = true;
          break;
        case Kind::kBoolConstant:
          slice.bool_bitmap[node.index >> 5] |= uint32_t(1) << (node.index & 31);
          break;
        case Kind::kFetchAddress:
        case Kind::kFetchData:
          slice.vertex_fetch_bitmap[node.index >> 5] |= uint32_t(1) << (node.index & 31);
          break;
        default:
          break;
      }
      for (uint32_t i = 0; i < node.child_count; ++i) {
        const uint64_t child = children_[node.first_child + i];
        if (visited.insert(child).second) {
          stack.push_back(child);
        }
      }
    }
    slice.hash = root;
    return true;
  }

 private:
  struct Node {
    Kind kind;
    uint32_t index;
    uint32_t first_child;
    uint32_t child_count;
  };

  uint64_t Make(Kind kind, const uint64_t* params, size_t param_count, const uint64_t* children,
                size_t child_count, uint32_t index = 0) {
    buffer_.clear();
    buffer_.push_back(uint64_t(kind));
    buffer_.push_back(param_count);
    buffer_.insert(buffer_.end(), params, params + param_count);
    buffer_.push_back(child_count);
    buffer_.insert(buffer_.end(), children, children + child_count);
    const uint64_t value = XXH3_64bits(buffer_.data(), buffer_.size() * sizeof(uint64_t));
    if (ids_.emplace(value, uint32_t(nodes_.size())).second) {
      nodes_.push_back({kind, index, uint32_t(children_.size()), uint32_t(child_count)});
      children_.insert(children_.end(), children, children + child_count);
    }
    return value;
  }
  uint64_t Make(Kind kind, std::initializer_list<uint64_t> params,
                std::initializer_list<uint64_t> children, uint32_t index = 0) {
    return Make(kind, params.begin(), params.size(), children.begin(), children.size(), index);
  }

  // A value that never matches another shader's.
  uint64_t Opaque(uint32_t address, uint32_t component) {
    return Make(Kind::kOpaque, {ucode_hash_, address, component}, {});
  }

  void Assign(uint64_t& slot, uint64_t value) {
    slot = condition_ ? Make(Kind::kSelect, {}, {condition_, value, slot}) : value;
  }

  void BeginInstruction(bool predicated, bool predicate_condition) {
    condition_ = exec_condition_;
    if (predicated) {
      const uint64_t test = Make(Kind::kPredicateTest, {uint64_t(predicate_condition)}, {p0_});
      condition_ = condition_ ? Make(Kind::kAnd, {}, {condition_, test}) : test;
    }
  }

  uint64_t Operand(const InstructionOperand& operand, uint32_t component, uint32_t address) {
    const SwizzleSource swizzle = operand.GetComponent(component);
    if (swizzle == SwizzleSource::k0 || swizzle == SwizzleSource::k1) {
      return Make(Kind::kConstant, {uint64_t(swizzle == SwizzleSource::k1)}, {});
    }
    const uint32_t c = uint32_t(swizzle);
    uint64_t value;
    switch (operand.storage_source) {
      case InstructionStorageSource::kRegister:
        if (operand.storage_addressing_mode != InstructionStorageAddressingMode::kAbsolute ||
            operand.storage_index >= xenos::kMaxShaderTempRegisters) {
          return Opaque(address, component);
        }
        value = registers_[operand.storage_index][c];
        break;
      case InstructionStorageSource::kConstantFloat:
        if (operand.storage_addressing_mode == InstructionStorageAddressingMode::kAbsolute) {
          value = Make(Kind::kFloatConstant, {operand.storage_index, c}, {},
                       operand.storage_index & 255);
        } else if (operand.storage_addressing_mode ==
                   InstructionStorageAddressingMode::kAddressRegisterRelative) {
          value = Make(Kind::kFloatConstantRelative, {operand.storage_index, c}, {a0_});
        } else {
          return Opaque(address, component);
        }
        break;
      default:
        return Opaque(address, component);
    }
    if (operand.is_absolute_value) {
      value = Make(Kind::kAbs, {}, {value});
    }
    if (operand.is_negated) {
      value = Make(Kind::kNegate, {}, {value});
    }
    return value;
  }

  // Stores result components (values by the result component before the
  // swizzle) like the translator's StoreResult.
  void Store(const InstructionResult& result, const uint64_t values[4]) {
    const uint32_t write_mask = result.GetUsedWriteMask();
    if (!write_mask) {
      return;
    }
    uint64_t* slots;
    switch (result.storage_target) {
      case InstructionStorageTarget::kRegister:
        if (result.storage_addressing_mode != InstructionStorageAddressingMode::kAbsolute ||
            result.storage_index >= xenos::kMaxShaderTempRegisters) {
          // May overwrite any register.
          valid_ = false;
          return;
        }
        slots = registers_[result.storage_index];
        break;
      case InstructionStorageTarget::kPosition:
        slots = position_;
        break;
      case InstructionStorageTarget::kPointSizeEdgeFlagKillVertex:
        slots = misc_;
        break;
      default:
        // Interpolators and memory exports don't affect the position.
        return;
    }
    for (uint32_t i = 0; i < 4; ++i) {
      if (!(write_mask & (uint32_t(1) << i))) {
        continue;
      }
      const SwizzleSource source = result.components[i];
      uint64_t value;
      if (source == SwizzleSource::k0 || source == SwizzleSource::k1) {
        value = Make(Kind::kConstant, {uint64_t(source == SwizzleSource::k1)}, {});
      } else {
        value = values[uint32_t(source)];
        if (result.is_clamped) {
          value = Make(Kind::kClamp, {}, {value});
        }
      }
      Assign(slots[i], value);
    }
  }

  void RunExec(const ParsedExecInstruction& exec) {
    // Past the end of the microcode: skipped, as in the translation.
    const uint32_t end = std::min(exec.instruction_address + exec.instruction_count,
                                  uint32_t(ucode_.size() / 3));
    uint32_t sequence = exec.sequence;
    for (uint32_t address = exec.instruction_address; address < end && valid_;
         ++address, sequence >>= 2) {
      const uint32_t* op_ptr = ucode_.data() + address * 3;
      if (sequence & 0b01) {
        const auto& op = *reinterpret_cast<const FetchInstruction*>(op_ptr);
        if (op.opcode() == FetchOpcode::kVertexFetch) {
          VertexFetch(op.vertex_fetch(), address);
        } else {
          TextureFetch(op.texture_fetch(), address);
        }
      } else {
        Alu(*reinterpret_cast<const AluInstruction*>(op_ptr), address);
      }
    }
  }

  void VertexFetch(const VertexFetchInstruction& op, uint32_t address) {
    ParsedVertexFetchInstruction instr;
    if (ParseVertexFetchInstruction(op, previous_vfetch_full_, instr)) {
      previous_vfetch_full_ = op;
    }
    const uint32_t fetch_constant = instr.operands[1].storage_index;
    // const_index_sel 3 encodes 96 for const_index 31, past the 96 vertex
    // fetch constants (and the slice's bitmap).
    if (fetch_constant >= 96) {
      valid_ = false;
      return;
    }
    BeginInstruction(instr.is_predicated, instr.predicate_condition);
    const auto& attributes = instr.attributes;
    if (!instr.is_mini_fetch) {
      // base + index * stride and the bound, from the fetch constant; reused
      // by the following vfetch_mini.
      uint64_t fetch_address;
      if (attributes.stride) {
        fetch_address = Make(Kind::kFetchAddress,
                             {fetch_constant, attributes.stride, uint64_t(attributes.is_index_rounded)},
                             {Operand(instr.operands[0], 0, address)}, fetch_constant);
      } else {
        fetch_address = Make(Kind::kFetchAddress, {fetch_constant, 0, 0}, {}, fetch_constant);
      }
      Assign(fetch_address_, fetch_address);
    }
    uint64_t values[4] = {};
    const uint32_t used = instr.result.GetUsedResultComponents();
    for (uint32_t c = 0; c < 4; ++c) {
      if (used & (uint32_t(1) << c)) {
        values[c] = Make(Kind::kFetchData,
                         {fetch_constant, uint64_t(attributes.data_format),
                          uint64_t(int64_t(attributes.offset)),
                          uint64_t(int64_t(attributes.exp_adjust)), uint64_t(attributes.is_signed),
                          uint64_t(attributes.is_integer), uint64_t(attributes.signed_rf_mode), c},
                         {fetch_address_}, fetch_constant);
      }
    }
    Store(instr.result, values);
  }

  void TextureFetch(const TextureFetchInstruction& op, uint32_t address) {
    ParsedTextureFetchInstruction instr;
    ParseTextureFetchInstruction(op, instr);
    if (!instr.has_result()) {
      return;
    }
    BeginInstruction(instr.is_predicated, instr.predicate_condition);
    uint64_t values[4];
    for (uint32_t c = 0; c < 4; ++c) {
      values[c] = Opaque(address, c);
    }
    Store(instr.result, values);
  }

  void Alu(const AluInstruction& op, uint32_t address) {
    ParsedAluInstruction instr;
    ParseAluInstruction(op, xenos::ShaderType::kVertex, instr);
    if (instr.IsNop()) {
      return;
    }
    BeginInstruction(instr.is_predicated, instr.predicate_condition);
    const uint8_t rounding =
        address < rounding_sensitive_.size() ? rounding_sensitive_[address] : uint8_t(0);

    // Both operations read the state before either writes.
    const AluVectorOpcodeInfo& vector_info = GetAluVectorOpcodeInfo(instr.vector_opcode);
    const uint32_t vector_used = instr.vector_and_constant_result.GetUsedResultComponents();
    const bool vector_state =
        (vector_info.changed_state &
         (kAluOpChangedStateAddressRegister | kAluOpChangedStatePredicate)) != 0;
    const bool vector_predicate = (vector_info.changed_state & kAluOpChangedStatePredicate) != 0;
    uint64_t vector_values[4] = {};
    for (uint32_t c = 0; c < 4; ++c) {
      if (vector_used & (uint32_t(1) << c)) {
        vector_values[c] = VectorNode(instr, vector_info, Kind::kVector, uint32_t(1) << c,
                                      {uint64_t(instr.vector_opcode), c, uint64_t(rounding & 1)},
                                      vector_predicate, address);
      }
    }
    uint64_t new_a0 = 0, new_p0 = 0;
    if (vector_state) {
      const uint64_t state =
          VectorNode(instr, vector_info, Kind::kVectorState, 0,
                     {uint64_t(instr.vector_opcode)}, vector_predicate, address);
      if (vector_info.changed_state & kAluOpChangedStateAddressRegister) {
        new_a0 = state;
      }
      if (vector_predicate) {
        new_p0 = state;
      }
    }

    const AluScalarOpcodeInfo& scalar_info = GetAluScalarOpcodeInfo(instr.scalar_opcode);
    const bool retain = instr.scalar_opcode == AluScalarOpcode::kRetainPrev;
    uint64_t scalar_value = ps_;
    uint64_t new_ps = ps_;
    if (!retain) {
      const bool reads_ps = instr.scalar_opcode == AluScalarOpcode::kAddsPrev ||
                            instr.scalar_opcode == AluScalarOpcode::kMulsPrev ||
                            instr.scalar_opcode == AluScalarOpcode::kMulsPrev2 ||
                            instr.scalar_opcode == AluScalarOpcode::kSubsPrev;
      const bool scalar_predicate = (scalar_info.changed_state & kAluOpChangedStatePredicate) != 0;
      std::array<uint64_t, 8> params = {uint64_t(instr.scalar_opcode), uint64_t((rounding >> 1) & 1),
                                        instr.scalar_operand_count};
      size_t param_count = 3;
      children_temp_.clear();
      for (uint32_t i = 0; i < instr.scalar_operand_count; ++i) {
        const InstructionOperand& operand = instr.scalar_operands[i];
        params[param_count++] = operand.component_count;
        for (uint32_t c = 0; c < operand.component_count; ++c) {
          children_temp_.push_back(Operand(operand, c, address));
        }
      }
      if (reads_ps) {
        children_temp_.push_back(ps_);
      }
      if (scalar_predicate) {
        children_temp_.push_back(p0_);
      }
      const std::vector<uint64_t> operands = children_temp_;
      scalar_value = Make(Kind::kScalar, params.data(), param_count, operands.data(),
                          operands.size());
      new_ps = scalar_value;
      if (scalar_info.changed_state &
          (kAluOpChangedStateAddressRegister | kAluOpChangedStatePredicate)) {
        const uint64_t state = Make(Kind::kScalarState, params.data(), param_count,
                                    operands.data(), operands.size());
        if (scalar_info.changed_state & kAluOpChangedStateAddressRegister) {
          new_a0 = state;
        }
        // The vector operation's predicate is kept if both write one.
        if (scalar_predicate && !vector_predicate) {
          new_p0 = state;
        }
      }
    }
    if (instr.scalar_result.is_clamped) {
      // The next instruction reads the saturated previous scalar.
      new_ps = Make(Kind::kClamp, {}, {new_ps});
    }

    Store(instr.vector_and_constant_result, vector_values);
    const uint64_t scalar_values[4] = {scalar_value, scalar_value, scalar_value, scalar_value};
    Store(instr.scalar_result, scalar_values);
    Assign(ps_, new_ps);
    if (new_a0) {
      Assign(a0_, new_a0);
    }
    if (new_p0) {
      Assign(p0_, new_p0);
    }
  }

  // A vector operation result component (result_components one bit) or its
  // address register / predicate change (0): the operand components needed.
  uint64_t VectorNode(const ParsedAluInstruction& instr, const AluVectorOpcodeInfo& info, Kind kind,
                      uint32_t result_components, std::initializer_list<uint64_t> head,
                      bool reads_predicate, uint32_t address) {
    std::array<uint64_t, 8> params = {};
    size_t param_count = 0;
    for (uint64_t value : head) {
      params[param_count++] = value;
    }
    children_temp_.clear();
    for (uint32_t i = 0; i < instr.vector_operand_count; ++i) {
      const uint32_t needed =
          GetAluVectorOpNeededSourceComponents(instr.vector_opcode, i + 1, result_components) &
          info.operand_components_used[i];
      params[param_count++] = needed;
      for (uint32_t c = 0; c < 4; ++c) {
        if (needed & (uint32_t(1) << c)) {
          children_temp_.push_back(Operand(instr.vector_operands[i], c, address));
        }
      }
    }
    if (reads_predicate) {
      children_temp_.push_back(p0_);
    }
    const std::vector<uint64_t> children = children_temp_;
    return Make(kind, params.data(), param_count, children.data(), children.size());
  }

  uint64_t ucode_hash_;
  const std::vector<uint32_t>& ucode_;
  const std::vector<uint8_t>& rounding_sensitive_;
  bool valid_ = true;

  uint64_t registers_[xenos::kMaxShaderTempRegisters][4];
  uint64_t p0_, a0_, ps_, fetch_address_;
  uint64_t position_[4];
  uint64_t misc_[3];
  uint64_t exec_condition_ = 0;
  uint64_t condition_ = 0;
  VertexFetchInstruction previous_vfetch_full_;

  std::unordered_map<uint64_t, uint32_t> ids_;
  std::vector<Node> nodes_;
  std::vector<uint64_t> children_;
  std::vector<uint64_t> buffer_;
  std::vector<uint64_t> children_temp_;
};

}  // namespace

void Shader::GatherPositionSlice() {
  position_slice_ = {};
  Slicer slicer(ucode_data_hash_, ucode_data_, alu_rounding_sensitive_results_);
  PositionSlice slice;
  if (!slicer.Run(cf_pair_index_bound_) ||
      !slicer.Finish(writes_point_size_edge_flag_kill_vertex_, slice)) {
    return;
  }
  slice.valid = true;
  position_slice_ = slice;
}

}  // namespace rex::graphics
