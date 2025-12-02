// Copyright 2021 Daniel Weber, Ahmad Ibrahim, Hamed Nemati, Michael Schwarz, Christian Rossow
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
//     limitations under the License.


#include "executor.h"

#include <setjmp.h>
#include <signal.h>
#include <sys/mman.h>

#include <cassert>
#include <cstddef>
#include <cstring>
#include <iostream>
#include <sstream>

#include "code_generator.h"
#include "logger.h"

namespace osiris {

Executor::Executor() {
  // allocate memory for memory accesses during execution
  for (size_t i = 0; i < execution_data_pages_.size(); i++) {
    void* addr = reinterpret_cast<void*>(kMemoryBegin + i * kPagesize);
    // check that page is not mapped
    int ret = msync(addr, kPagesize, 0);
    if (ret != -1 || errno != ENOMEM) {
      LOG_ERROR("Execution page is already mapped. Aborting!");
      std::exit(1);
    }
    char* page = static_cast<char*>(mmap(addr,
                                         kPagesize,
                                         PROT_READ | PROT_WRITE,
                                         MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS,
                                         -1,
                                         0));

    if (page != reinterpret_cast<void*>(kMemoryBegin + i * kPagesize) || page == MAP_FAILED) {
      LOG_ERROR("Couldn't allocate memory for execution (data memory). Aborting!");
      std::exit(1);
    }
    execution_data_pages_[i] = page;
  }

  // allocate memory that holds the actual instructions we execute
  for (size_t i = 0; i < execution_code_pages_.size(); i++) {
    execution_code_pages_[i] = static_cast<char*>(mmap(nullptr,
                                                       kPagesize,
                                                       PROT_READ | PROT_WRITE | PROT_EXEC,
                                                       MAP_PRIVATE | MAP_ANONYMOUS,
                                                       -1,
                                                       0));
    if (execution_code_pages_[i] == MAP_FAILED) {
      LOG_ERROR("Couldn't allocate memory for execution (exec memory). Aborting!");
      std::exit(1);
    }
  }

#if DEBUGMODE == 0
  // if we are not in DEBUGMODE this will instead be inlined in Executor::ExecuteCodePage()
#if defined(RISCV)
  // RISC-V also needs SIGBUS for memory alignment issues
  std::array<int, 5> signals_to_handle = {SIGSEGV, SIGILL, SIGFPE, SIGTRAP, SIGBUS};
#else
  std::array<int, 4> signals_to_handle = {SIGSEGV, SIGILL, SIGFPE, SIGTRAP};
#endif
  // register fault handler
  RegisterFaultHandler<signals_to_handle.size()>(signals_to_handle);
#endif
}

Executor::~Executor() {
#if DEBUGMODE == 0
  // if we are not in DEBUGMODE this will instead be inlined in Executor::ExecuteCodePage()
#if defined(RISCV)
  std::array<int, 5> signals_to_handle = {SIGSEGV, SIGILL, SIGFPE, SIGTRAP, SIGBUS};
#else
  std::array<int, 4> signals_to_handle = {SIGSEGV, SIGILL, SIGFPE, SIGTRAP};
#endif
  UnregisterFaultHandler<signals_to_handle.size()>(signals_to_handle);
#endif
}

int Executor::TestResetSequence(const byte_array& trigger_sequence,
                                const byte_array& measurement_sequence,
                                const byte_array& reset_sequence,
                                int no_testruns,
                                int reset_executions_amount,
                                int64_t* cycles_difference) {
  byte_array nop_sequence = CreateSequenceOfNOPs(reset_sequence.size());
  std::vector<int64_t> clean_runs;
  std::vector<int64_t> noisy_runs;
  clean_runs.reserve(no_testruns);
  noisy_runs.reserve(no_testruns);

  // intuition:
  //  given a valid measure and trigger sequence:
  //  when reset;measure == trigger;reset;measure (or very small diff) -> reset sequence works
  CreateResetTestrunCode(0, nop_sequence, measurement_sequence, reset_sequence,
                         reset_executions_amount);
  CreateResetTestrunCode(1, trigger_sequence, measurement_sequence, reset_sequence,
                         reset_executions_amount);
  for (int i = 0; i < no_testruns; i++) {
    // get timing with reset sequence
    uint64_t cycles_elapsed_reset_measure;
    int error = ExecuteTestrun(0, &cycles_elapsed_reset_measure);
    if (error) {
      // abort
      *cycles_difference = -1;
      return 1;
    }
    clean_runs.push_back(cycles_elapsed_reset_measure);
  }

  for (int i = 0; i < no_testruns; i++) {
    // get timing without reset sequence
    uint64_t cycles_elapsed_trigger_reset_measure;
    int error = ExecuteTestrun(1, &cycles_elapsed_trigger_reset_measure);
    if (error) {
      // abort
      *cycles_difference = -1;
      return 1;
    }
    noisy_runs.push_back(cycles_elapsed_trigger_reset_measure);
  }
  *cycles_difference = static_cast<int64_t>(median<int64_t>(clean_runs) -
      median<int64_t>(noisy_runs));
  return 0;
}

int Executor::TestSequenceTriple(const byte_array& trigger_sequence,
                                 const byte_array& measurement_sequence,
                                 const byte_array& reset_sequence,
                                 int no_testruns,
                                 int64_t* cycles_difference) {
  std::vector<int64_t> results;
  CreateTestrunCode(0, trigger_sequence, reset_sequence, measurement_sequence, 1);
  CreateTestrunCode(1, reset_sequence, trigger_sequence, measurement_sequence, 1);
  for (int i = 0; i < no_testruns; i++) {
    // get timing for first experiment
    uint64_t cycles_elapsed_trigger_reset;
    int error = ExecuteTestrun(0, &cycles_elapsed_trigger_reset);
    if (error) {
      // abort
      *cycles_difference = -1;
      return 1;
    }

    // get timing for second experiment
    uint64_t cycles_elapsed_reset_trigger;
    error = ExecuteTestrun(1, &cycles_elapsed_reset_trigger);
    if (error) {
      // abort
      *cycles_difference = -1;
      return 1;
    }
    int64_t cycles_difference_per_run = static_cast<int64_t>(cycles_elapsed_trigger_reset) -
        static_cast<int64_t>(cycles_elapsed_reset_trigger);
    results.push_back(cycles_difference_per_run);
  }
  *cycles_difference = static_cast<int64_t>(median<int64_t>(results));
  return 0;
}

int Executor::TestTriggerSequence(const byte_array& trigger_sequence,
                                  const byte_array& measurement_sequence,
                                  const byte_array& reset_sequence,
                                  bool execute_trigger_only_in_speculation,
                                  int no_testruns,
                                  int reset_executions_amount,
                                  int64_t* cycles_difference) {
  // disabled for performance reasons (on 2020-09-03 by Osiris dev)
  // can be enabled again without losing too much performance
  byte_array nop_sequence;// = CreateSequenceOfNOPs(trigger_sequence.size());

  // vectors are preallocated and just get cleared on everyrun for performance
  results_trigger.clear();
  results_notrigger.clear();
  results_trigger.reserve(no_testruns);
  results_notrigger.reserve(no_testruns);


  if (execute_trigger_only_in_speculation) {
    CreateSpeculativeTriggerTestrunCode(0, measurement_sequence,
                                        trigger_sequence,
                                        reset_sequence, reset_executions_amount);
    CreateSpeculativeTriggerTestrunCode(1, measurement_sequence,
                                        nop_sequence,
                                        reset_sequence, reset_executions_amount);
  } else {
    CreateTestrunCode(0, reset_sequence, trigger_sequence, measurement_sequence,
                      reset_executions_amount);
    CreateTestrunCode(1, reset_sequence, nop_sequence, measurement_sequence,
                      reset_executions_amount);
  }

  // get timing with trigger sequence
  for (int i = 0; i < no_testruns; i++) {
    uint64_t cycles_elapsed_trigger;
    int error = ExecuteTestrun(0, &cycles_elapsed_trigger);
    if (error) {
      // abort
      *cycles_difference = -1;
      return 1;
    }
    if (cycles_elapsed_trigger <= 5000) {
      results_trigger.emplace_back(cycles_elapsed_trigger);
    }
  }

  for (int i = 0; i < no_testruns; i++) {
    // get timing without trigger sequence
    uint64_t cycles_elapsed_notrigger;
    int error = ExecuteTestrun(1, &cycles_elapsed_notrigger);
    if (error) {
      // abort
      *cycles_difference = -1;
      return 1;
    }
    if (cycles_elapsed_notrigger <= 5000) {
      results_notrigger.emplace_back(cycles_elapsed_notrigger);
    }
  }
  double median_trigger = median<int64_t>(results_trigger);
  double median_notrigger = median<int64_t>(results_notrigger);
  *cycles_difference = static_cast<int64_t>(median_notrigger - median_trigger);
  return 0;
}

void Executor::CreateResetTestrunCode(int codepage_no, const byte_array& trigger_sequence,
                                      const byte_array& measurement_sequence,
                                      const byte_array& reset_sequence,
                                      int reset_executions_amount) {
  ClearDataPage();
  InitializeCodePage(codepage_no);

  // prolog
  AddProlog(codepage_no);
  AddInstructionToCodePage(codepage_no, trigger_sequence);
  AddSerializeInstructionToCodePage(codepage_no);

  // try to reset microarchitectural state again
  assert(reset_executions_amount <= 100);  // else we need to increase guardian stack space
  for (int i = 0; i < reset_executions_amount; i++) {
    AddInstructionToCodePage(codepage_no, reset_sequence);
  }
  AddSerializeInstructionToCodePage(codepage_no);

  // time measurement sequence
  AddTimerStartToCodePage(codepage_no);
  AddInstructionToCodePage(codepage_no, measurement_sequence);
  AddTimerEndToCodePage(codepage_no);

  // return timing result and epilog
  MakeTimerResultReturnValue(codepage_no);
  AddEpilog(codepage_no);

  // make sure that we do not exceed page boundaries
  assert(code_pages_last_written_index_[codepage_no] < kPagesize);
}

void Executor::CreateTestrunCode(int codepage_no, const byte_array& first_sequence,
                                 const byte_array& second_sequence,
                                 const byte_array& measurement_sequence,
                                 int first_sequence_executions_amount) {
  ClearDataPage();
  InitializeCodePage(codepage_no);

  // prolog
  AddProlog(codepage_no);
  AddSerializeInstructionToCodePage(codepage_no);

  // first sequence
  // if we need more we also have to increase the guardian stack space
  assert(first_sequence_executions_amount <= 100);
  for (int i = 0; i < first_sequence_executions_amount; i++) {
    AddInstructionToCodePage(codepage_no, first_sequence);
  }
  AddSerializeInstructionToCodePage(codepage_no);

  // second sequence
  AddInstructionToCodePage(codepage_no, second_sequence);
  AddSerializeInstructionToCodePage(codepage_no);

  // time measurement sequence
  AddTimerStartToCodePage(codepage_no);
  AddInstructionToCodePage(codepage_no, measurement_sequence);
  AddTimerEndToCodePage(codepage_no);

  // return timing result and epilog
  MakeTimerResultReturnValue(codepage_no);
  AddEpilog(codepage_no);

  // make sure that we do not exceed page boundaries
  assert(code_pages_last_written_index_[codepage_no] < kPagesize);
}

void Executor::CreateSpeculativeTriggerTestrunCode(int codepage_no,
                                                   const byte_array& measurement_sequence,
                                                   const byte_array& trigger_sequence,
                                                   const byte_array& reset_sequence,
                                                   int reset_executions_amount) {
  ClearDataPage();
  InitializeCodePage(codepage_no);

  // prolog
  AddProlog(codepage_no);
  AddSerializeInstructionToCodePage(codepage_no);

  // reset microarchitectural state sequence
  // if the number is higher we need to make sure that we have enough "unimportet guardian" stack space
  assert(reset_executions_amount <= 100);
  for (int i = 0; i < reset_executions_amount; i++) {
    AddInstructionToCodePage(codepage_no, reset_sequence);
  }
  AddSerializeInstructionToCodePage(codepage_no);

#if defined(RISCV)
  //
  // RISC-V Spectre-RSB implementation
  //
  // Pattern:
  //   jal ra, _retp         ; pushes return address to RSB, jumps to _retp
  //   <trigger_sequence>    ; executed speculatively (RSB predicts return here)
  //   j _end                ; speculative jump to end (use 4-byte JAL x0)
  // _retp:
  //   auipc ra, 0           ; load PC into ra
  //   addi ra, ra, <offset> ; add offset to reach _end
  //   ret                   ; mispredicted return (RSB says go after jal)
  // _end:
  //   <measurement code>
  //

  // Instruction sizes:
  // JAL rd, offset: 4 bytes
  // AUIPC rd, imm: 4 bytes
  // ADDI rd, rs1, imm: 4 bytes
  // C.JR ra (ret): 2 bytes

  constexpr size_t JAL_SIZE = 4;
  constexpr size_t AUIPC_SIZE = 4;
  constexpr size_t ADDI_SIZE = 4;
  constexpr size_t RET_SIZE = 2;

  // JAL offset: from JAL instruction to _retp
  // _retp is after: JAL + trigger_sequence + J_END (another JAL x0)
  size_t trigger_size = trigger_sequence.size();
  int32_t jal_offset = static_cast<int32_t>(JAL_SIZE + trigger_size + JAL_SIZE);

  // J_END offset: from J_END instruction to _end
  // _end is after: AUIPC + ADDI + RET
  int32_t j_end_offset = static_cast<int32_t>(AUIPC_SIZE + ADDI_SIZE + RET_SIZE);

  // ADDI offset: from AUIPC instruction to _end
  // _end is after: ADDI + RET
  int32_t addi_offset = static_cast<int32_t>(ADDI_SIZE + RET_SIZE);

  // Encode JAL rd, offset
  // JAL format: imm[20|10:1|11|19:12] rd[4:0] opcode[6:0]
  // opcode = 0x6f
  auto encode_jal = [](int rd, int32_t imm) -> uint32_t {
    uint32_t imm20 = (imm >> 20) & 0x1;
    uint32_t imm10_1 = (imm >> 1) & 0x3ff;
    uint32_t imm11 = (imm >> 11) & 0x1;
    uint32_t imm19_12 = (imm >> 12) & 0xff;
    return (imm20 << 31) | (imm10_1 << 21) | (imm11 << 20) |
           (imm19_12 << 12) | (rd << 7) | 0x6f;
  };

  // Encode ADDI rd, rs1, imm
  // ADDI format: imm[11:0] rs1[4:0] funct3[2:0] rd[4:0] opcode[6:0]
  // funct3 = 0, opcode = 0x13
  auto encode_addi = [](int rd, int rs1, int32_t imm) -> uint32_t {
    return ((imm & 0xfff) << 20) | (rs1 << 15) | (0 << 12) | (rd << 7) | 0x13;
  };

  // Helper to convert uint32_t to byte array (little endian)
  auto uint32_to_bytes = [](uint32_t val) -> byte_array {
    byte_array bytes;
    bytes.push_back(std::byte{static_cast<unsigned char>(val & 0xff)});
    bytes.push_back(std::byte{static_cast<unsigned char>((val >> 8) & 0xff)});
    bytes.push_back(std::byte{static_cast<unsigned char>((val >> 16) & 0xff)});
    bytes.push_back(std::byte{static_cast<unsigned char>((val >> 24) & 0xff)});
    return bytes;
  };

  // Generate the instructions
  uint32_t jal_ra_instr = encode_jal(1, jal_offset);     // jal ra, _retp (rd=1 is ra)
  uint32_t jal_x0_instr = encode_jal(0, j_end_offset);   // j _end (jal x0, offset)
  uint32_t addi_instr = encode_addi(1, 1, addi_offset);  // addi ra, ra, offset

  // AUIPC ra, 0 = 0x00000097
  constexpr char INST_AUIPC_RA_0[] = "\x97\x00\x00\x00";

  // RET (c.jr ra) = 0x8082
  constexpr char INST_RET_RISCV[] = "\x82\x80";

  // Emit JAL ra, _retp
  AddInstructionToCodePage(codepage_no, uint32_to_bytes(jal_ra_instr));

  // Speculation starts here - RSB predicts return to after JAL
  AddInstructionToCodePage(codepage_no, trigger_sequence);

  // J to _end (jal x0, offset) - still speculative
  AddInstructionToCodePage(codepage_no, uint32_to_bytes(jal_x0_instr));

  // _retp: Target of JAL
  // AUIPC ra, 0
  AddInstructionToCodePage(codepage_no, INST_AUIPC_RA_0, 4);

  // ADDI ra, ra, offset
  AddInstructionToCodePage(codepage_no, uint32_to_bytes(addi_instr));

  // RET (mispredicted by RSB)
  AddInstructionToCodePage(codepage_no, INST_RET_RISCV, 2);

  // _end: Both speculation and architectural paths meet here

#else
  //
  // x86-64 Spectre-RSB implementation
  //
  // call rel32
  constexpr char INST_RELATIVE_CALL[] = "\xe8\xff\xff\xff\xff";
  // jmp rel32
  constexpr char INST_RELATIVE_JMP[] = "\xe9\xff\xff\xff\xff";
  // lea rax, [rip + offset]
  constexpr char INST_LEA_RAX_DEREF_RIP_PLUS_OFFSET[] = "\x48\x8d\x05\xff\xff\xff\xff";
  // mov [rsp], rax
  constexpr char INST_MOV_DEREF_RSP_RAX[] = "\x48\x89\x04\x24";
  // ret
  constexpr char INST_RET[] = "\xc3";

  // note that for all following calculations sizeof has the additional '\0', hence the - 1
  // we use this to generate a call which can be misprecided; target is behind the speculated code
  int32_t call_displacement = trigger_sequence.size() + sizeof(INST_RELATIVE_JMP) - 1;
  // we use this to redirect speculation to the same end as the manipulated stack
  int32_t jmp_displacement = sizeof(INST_LEA_RAX_DEREF_RIP_PLUS_OFFSET) - 1 +
      sizeof(INST_MOV_DEREF_RSP_RAX) - 1 + sizeof(INST_RET) - 1;
  // we use this to generate the actual address where we return and replace
  // the saved rip on the stack before calling RET
  int32_t lea_rip_displacement = sizeof(INST_MOV_DEREF_RSP_RAX) - 1 +
      sizeof(INST_RET) - 1;

  byte_array jmp_displacement_encoded = NumberToBytesLE(jmp_displacement, 4);
  byte_array call_displacement_encoded = NumberToBytesLE(call_displacement, 4);
  byte_array lea_rip_displacement_encoded = NumberToBytesLE(lea_rip_displacement, 4);

  // only place opcode and add offset manually
  AddInstructionToCodePage(codepage_no, INST_RELATIVE_CALL, 1);
  AddInstructionToCodePage(codepage_no, call_displacement_encoded);


  // speculation starts here as return address is mispredicted
  AddInstructionToCodePage(codepage_no, trigger_sequence);
  // this is still only accessible during speculation to redirect speculation to the correct jumpout
  // only place opcode and add offset manually
  AddInstructionToCodePage(codepage_no, INST_RELATIVE_JMP, 1);
  AddInstructionToCodePage(codepage_no, jmp_displacement_encoded);
  //
  // speculation ends here
  //


  // Target of CALL_DISPLACEMENT
  // change the return address on the stack to trigger the missspeculation of the RET
  // only place opcode and add offset manually
  AddInstructionToCodePage(codepage_no, INST_LEA_RAX_DEREF_RIP_PLUS_OFFSET,
                                      3);
  AddInstructionToCodePage(codepage_no, lea_rip_displacement_encoded);
  // wanted return address is now in RAX hence we can manipulate the stack now
  AddInstructionToCodePage(codepage_no, INST_MOV_DEREF_RSP_RAX,
                                      4);
  // return address was manipulated hence RET will return to the correct code but
  // will be mispredicted
  AddInstructionToCodePage(codepage_no, INST_RET, 1);

  // target of LEA_RIP_DISPLACEMENT (manipulated RET) and JMP_DISPLACEMENT
#endif

  // serialize after trigger
  //page_idx = AddSerializeInstructionToCodePage(page_idx, codepage_no);

  // time measurement sequence
  AddTimerStartToCodePage(codepage_no);
  AddInstructionToCodePage(codepage_no, measurement_sequence);
  AddTimerEndToCodePage(codepage_no);

  // return timing result and epilog
  MakeTimerResultReturnValue(codepage_no);
  AddEpilog(codepage_no);

  // make sure that we do not exceed page boundaries
  assert(code_pages_last_written_index_[codepage_no] < kPagesize);
}

int Executor::ExecuteTestrun(int codepage_no, uint64_t* cycles_elapsed) {
  return ExecuteCodePage(execution_code_pages_[codepage_no], cycles_elapsed);
}

void Executor::ClearDataPage() {
  for (const auto& datapage : execution_data_pages_) {
    memset(datapage, '\0', kPagesize);
  }
}

void Executor::InitializeCodePage(int codepage_no) {
  assert(codepage_no < static_cast<int>(execution_code_pages_.size()));

#if defined(RISCV)
  // RISC-V: c.nop is 2 bytes (0x0001), but we use 4-byte nop for alignment
  // Fill with 4-byte NOPs (addi x0, x0, 0 = 0x00000013)
  uint32_t* page = reinterpret_cast<uint32_t*>(execution_code_pages_[codepage_no]);
  constexpr uint32_t INST_NOP_4BYTE = 0x00000013;  // addi x0, x0, 0
  for (size_t i = 0; i < kPagesize / 4; i++) {
    page[i] = INST_NOP_4BYTE;
  }
  // Add RET (c.jr ra = 0x8082) as last instruction
  // Place it at the end, 2-byte aligned
  constexpr uint16_t INST_RET = 0x8082;  // c.jr ra (compressed ret)
  uint16_t* ret_loc = reinterpret_cast<uint16_t*>(execution_code_pages_[codepage_no] + kPagesize - 2);
  *ret_loc = INST_RET;
#else
  constexpr char INST_RET = '\xc3';
  constexpr char INST_NOP = '\x90';
  memset(execution_code_pages_[codepage_no], INST_NOP, kPagesize);
  // add RET as last instruction (even though AddEpilog adds a RET it could happen that a
  // jump skips it)
  execution_code_pages_[codepage_no][kPagesize - 1] = INST_RET;
#endif

  // reset index to write
  code_pages_last_written_index_[codepage_no] = 0;
}

void Executor::AddProlog(int codepage_no) {
  // NOTE: everything in this function must be mirrored by AddEpilog

#if defined(RISCV)
  // RISC-V prolog for C910
  // Save only registers we actually use: ra, s0 (frame pointer)
  // Timing uses t3/t4 (caller-saved, no need to save)
  // Generated instructions only use caller-saved registers (a0-a3, t0-t2)
  // Stack frame: 16 bytes (2 regs * 8 bytes)

  // addi sp, sp, -16
  constexpr char INST_ADDI_SP_SP_MINUS16[] = "\x13\x01\x01\xff";  // addi sp, sp, -16
  // sd ra, 0(sp)
  constexpr char INST_SD_RA_0_SP[] = "\x06\xe0";
  // sd s0, 8(sp)
  constexpr char INST_SD_S0_8_SP[] = "\x22\xe4";
  // mv s0, sp (save frame pointer)
  constexpr char INST_MV_S0_SP[] = "\x0a\x84";

  // Allocate stack frame
  AddInstructionToCodePage(codepage_no, INST_ADDI_SP_SP_MINUS16, 4);

  // Save callee-saved registers we use
  AddInstructionToCodePage(codepage_no, INST_SD_RA_0_SP, 2);
  AddInstructionToCodePage(codepage_no, INST_SD_S0_8_SP, 2);

  // Save frame pointer
  AddInstructionToCodePage(codepage_no, INST_MV_S0_SP, 2);

  // Create additional stack space for instruction testing (2048 bytes max with addi)
  // addi sp, sp, -2048
  constexpr char INST_ADDI_SP_SP_MINUS2048[] = "\x13\x01\x01\x80";
  AddInstructionToCodePage(codepage_no, INST_ADDI_SP_SP_MINUS2048, 4);

  // Initialize registers a0-a3 and t0-t2 to point to memory locations (0x13370000)
  // lui loads upper 20 bits, so lui rd, 0x13370 gives rd = 0x13370000
  // This matches kMemoryBegin and allows load/store/atomic instructions to work
  constexpr char INST_LUI_A0_0x13370[] = "\x37\x05\x37\x13";  // lui a0, 0x13370
  constexpr char INST_LUI_A1_0x13370[] = "\xb7\x05\x37\x13";  // lui a1, 0x13370
  constexpr char INST_LUI_A2_0x13370[] = "\x37\x06\x37\x13";  // lui a2, 0x13370
  constexpr char INST_LUI_A3_0x13370[] = "\xb7\x06\x37\x13";  // lui a3, 0x13370
  constexpr char INST_LUI_T0_0x13370[] = "\xb7\x02\x37\x13";  // lui t0, 0x13370
  constexpr char INST_LUI_T1_0x13370[] = "\x37\x03\x37\x13";  // lui t1, 0x13370
  constexpr char INST_LUI_T2_0x13370[] = "\xb7\x03\x37\x13";  // lui t2, 0x13370

  AddInstructionToCodePage(codepage_no, INST_LUI_A0_0x13370, 4);
  AddInstructionToCodePage(codepage_no, INST_LUI_A1_0x13370, 4);
  AddInstructionToCodePage(codepage_no, INST_LUI_A2_0x13370, 4);
  AddInstructionToCodePage(codepage_no, INST_LUI_A3_0x13370, 4);
  AddInstructionToCodePage(codepage_no, INST_LUI_T0_0x13370, 4);
  AddInstructionToCodePage(codepage_no, INST_LUI_T1_0x13370, 4);
  AddInstructionToCodePage(codepage_no, INST_LUI_T2_0x13370, 4);

#else
  // x86-64 prolog
  constexpr char INST_PUSH_RBX_RSP_RBP[] = "\x53\x54\x55";
  constexpr char INST_PUSH_R12_R13_R14_R15[] = "\x41\x54\x41\x55\x41\x56\x41\x57";
  constexpr char INST_SUB_RSP_0x8[] = "\x48\x83\xec\x08";
  constexpr char INST_STMXCSR_RSP[] = "\x0f\xae\x1c\x24";
  constexpr char INST_FSTCW_RSP[] = "\x9b\xd9\x3c\x24";
  constexpr char INST_MOV_RBP_RSP[] = "\x48\x89\xe5";
  constexpr char INST_SUB_RSP_0x1000[] = "\x48\x81\xec\x00\x10\x00\x00";


  // safe all callee-saved registers (according to System V amd64 ABI)
  AddInstructionToCodePage(codepage_no, INST_PUSH_RBX_RSP_RBP,
                                                 3);
  AddInstructionToCodePage(codepage_no, INST_PUSH_R12_R13_R14_R15,
                                          8);

  // save MXCSR register (misconfigured MXCSR can lead to floating point exceptions)
  AddInstructionToCodePage(codepage_no, INST_SUB_RSP_0x8,
                                          4);
  AddInstructionToCodePage(codepage_no, INST_STMXCSR_RSP,
                                          4);

  // save x87 FPU control word (according to System V amd64 ABI)
  AddInstructionToCodePage(codepage_no, INST_SUB_RSP_0x8,
                                          4);
  AddInstructionToCodePage(codepage_no, INST_FSTCW_RSP,
                                          4);

  // save stackpointer in RBP (in case some instruction changes the RSP value)
  AddInstructionToCodePage(codepage_no, INST_MOV_RBP_RSP, 3);

  // create room on stack that is big enough in case some instructions trashes stack values
  // (e.g. PUSH/POP)
  AddInstructionToCodePage(codepage_no, INST_SUB_RSP_0x1000, 7);

  // initialize registers R8, RAX, RDI, RSI, RDX and XMM0 to point to memory locations
  // NOTE: this must match the memory registers in the code generation
  // last 4 bytes encode the immediate in little endian
  constexpr char INST_MOV_R8_0xffffffff[] = "\x49\xc7\xc0\xff\xff\xff\xff";
  constexpr char INST_MOV_RAX_0xffffffff[] = "\x48\xc7\xc0\xff\xff\xff\xff";
  constexpr char INST_MOV_RDI_0xffffffff[] = "\x48\xc7\xc7\xff\xff\xff\xff";
  constexpr char INST_MOV_RSI_0xffffffff[] = "\x48\xc7\xc6\xff\xff\xff\xff";
  constexpr char INST_MOV_RDX_0xffffffff[] = "\x48\xc7\xc2\xff\xff\xff\xff";
  byte_array encoded_immediate = NumberToBytesLE(kMemoryBegin, 4);
  constexpr char INST_MOVQ_XMM0_R8[] = "\x66\x49\x0f\x6e\xc0";

  // add only the first 3 instruction bytes and add the encoded address manually
  AddInstructionToCodePage(codepage_no, INST_MOV_R8_0xffffffff, 3);
  AddInstructionToCodePage(codepage_no, encoded_immediate);

  AddInstructionToCodePage(codepage_no, INST_MOV_RAX_0xffffffff, 3);
  AddInstructionToCodePage(codepage_no, encoded_immediate);

  AddInstructionToCodePage(codepage_no, INST_MOV_RDI_0xffffffff, 3);
  AddInstructionToCodePage(codepage_no, encoded_immediate);

  AddInstructionToCodePage(codepage_no, INST_MOV_RSI_0xffffffff, 3);
  AddInstructionToCodePage(codepage_no, encoded_immediate);

  AddInstructionToCodePage(codepage_no, INST_MOV_RDX_0xffffffff, 3);
  AddInstructionToCodePage(codepage_no, encoded_immediate);

  AddInstructionToCodePage(codepage_no, INST_MOVQ_XMM0_R8, 5);
#endif
}

void Executor::AddEpilog(int codepage_no) {
  // NOTE: everything in this function must be mirrored by AddProlog

#if defined(RISCV)
  // RISC-V epilog for C910
  // Restore only registers we saved: ra, s0
  // Timing uses t3/t4 (caller-saved, no need to restore)
  // mv sp, s0
  constexpr char INST_MV_SP_S0[] = "\x22\x81";

  // ld ra, 0(sp)
  constexpr char INST_LD_RA_0_SP[] = "\x82\x60";
  // ld s0, 8(sp)
  constexpr char INST_LD_S0_8_SP[] = "\x22\x64";

  // addi sp, sp, 16 (deallocate stack frame)
  constexpr char INST_ADDI_SP_SP_16[] = "\x13\x01\x01\x01";  // addi sp, sp, 16
  // ret (c.jr ra)
  constexpr char INST_RET[] = "\x82\x80";

  // Restore stack pointer from frame pointer
  AddInstructionToCodePage(codepage_no, INST_MV_SP_S0, 2);

  // Restore callee-saved registers
  AddInstructionToCodePage(codepage_no, INST_LD_RA_0_SP, 2);
  AddInstructionToCodePage(codepage_no, INST_LD_S0_8_SP, 2);

  // Deallocate stack frame
  AddInstructionToCodePage(codepage_no, INST_ADDI_SP_SP_16, 4);

  // Return
  AddInstructionToCodePage(codepage_no, INST_RET, 2);

#else
  // x86-64 epilog
  constexpr char INST_CLD[] = "\xfc";
  constexpr char INST_POP_R15_R14_R13_R12[] = "\x41\x5f\x41\x5e\x41\x5d\x41\x5c";
  constexpr char INST_POP_RBP_RSP_RBX[] = "\x5d\x5c\x5b";
  constexpr char INST_MOV_RSP_RBP[] = "\x48\x89\xec";
  constexpr char INST_RET[] = "\xc3";
  constexpr char INST_ADD_RSP_0x8[] = "\x48\x83\xc4\x08";
  constexpr char INST_LDMXCSR_RSP[] = "\x0f\xae\x14\x24";
  constexpr char INST_FLDCW_RSP[] = "\xd9\x2c\x24";

  // System-V abi specifies that DF is always zero upon function return
  AddInstructionToCodePage(codepage_no, INST_CLD, 1);
  // restore stack
  AddInstructionToCodePage(codepage_no, INST_MOV_RSP_RBP, 3);

  // restore x87 FPU control word
  AddInstructionToCodePage(codepage_no, INST_FLDCW_RSP, 3);
  AddInstructionToCodePage(codepage_no, INST_ADD_RSP_0x8, 4);

  // restore MXCSR register
  AddInstructionToCodePage(codepage_no, INST_LDMXCSR_RSP, 4);
  AddInstructionToCodePage(codepage_no, INST_ADD_RSP_0x8, 4);

  // restore registers
  AddInstructionToCodePage(codepage_no, INST_POP_R15_R14_R13_R12, 8);
  AddInstructionToCodePage(codepage_no, INST_POP_RBP_RSP_RBX, 3);

  // insert return
  AddInstructionToCodePage(codepage_no, INST_RET, 1);
#endif
}

void Executor::AddSerializeInstructionToCodePage(int codepage_no) {
#if defined(RISCV)
  // RISC-V: use fence to serialize instruction stream
  // fence iorw, iorw
  constexpr char INST_FENCE_IORW[] = "\x0f\x00\xf0\x0f";
  AddInstructionToCodePage(codepage_no, INST_FENCE_IORW, 4);
#else
  // x86: insert CPUID to serialize instruction stream
  constexpr char INST_XOR_EAX_EAX_CPUID[] = "\x31\xc0\x0f\xa2";
  AddInstructionToCodePage(codepage_no, INST_XOR_EAX_EAX_CPUID, 4);
#endif
}

void Executor::AddTimerStartToCodePage(int codepage_no) {
#if defined(RISCV)
  // RISC-V: fence + rdcycle for timing
  // Use t3/t4 for timing - these are caller-saved registers (not used by tested instructions)
  // t3 = x28, t4 = x29
  // fence rw, rw
  constexpr char INST_FENCE[] = "\x0f\x00\x30\x03";
  // rdcycle t3 (save start time in t3)
  // rdcycle is csrrs rd, cycle, x0; for t3 (x28) it's 0xc0002e73
  constexpr char INST_RDCYCLE_T3[] = "\x73\x2e\x00\xc0";

  AddInstructionToCodePage(codepage_no, INST_FENCE, 4);
  AddInstructionToCodePage(codepage_no, INST_RDCYCLE_T3, 4);
  AddInstructionToCodePage(codepage_no, INST_FENCE, 4);

#else
  // x86: mfence + cpuid + rdtsc/rdpru
  constexpr char INST_MFENCE[] = "\x0f\xae\xf0";
  constexpr char INST_XOR_EAX_EAX_CPUID[] = "\x31\xc0\x0f\xa2";
  // note that we can use R10 as it is caller-saved
  constexpr char INST_MOV_R10_RAX[] = "\x49\x89\xc2";

  AddInstructionToCodePage(codepage_no, INST_MFENCE, 3);
  AddInstructionToCodePage(codepage_no, INST_XOR_EAX_EAX_CPUID, 4);
#if defined(INTEL)
  constexpr char INST_RDTSC[] = "\x0f\x31";
  AddInstructionToCodePage(codepage_no, INST_RDTSC, 2);
#elif defined(AMD)
  constexpr char INST_MOV_ECX_1_RDPRU[] = "\xb9\x01\x00\x00\x00\x0f\x01\xfd";
  // for AMD we use RDPRU to read the APERF register which makes a more stable timer than RDTSC
  AddInstructionToCodePage(codepage_no, INST_MOV_ECX_1_RDPRU, 8);
#endif
  // move result to R10 s.t. we can use it later in AddTimerEndToCodePage
  AddInstructionToCodePage(codepage_no, INST_MOV_R10_RAX, 3);
#endif
}

void Executor::AddTimerEndToCodePage(int codepage_no) {
#if defined(RISCV)
  // RISC-V: fence + rdcycle + sub for timing
  // Use t3/t4 for timing - these are caller-saved registers (not used by tested instructions)
  // t3 = x28, t4 = x29
  // fence rw, rw
  constexpr char INST_FENCE[] = "\x0f\x00\x30\x03";
  // rdcycle t4 (get end time in t4)
  // rdcycle is csrrs rd, cycle, x0; for t4 (x29) it's 0xc0002ef3
  constexpr char INST_RDCYCLE_T4[] = "\xf3\x2e\x00\xc0";
  // sub a0, t4, t3 (a0 = t4 - t3 = elapsed cycles)
  // sub rd, rs1, rs2: opcode=0x33, funct3=0, funct7=0x20
  // rd=a0(10), rs1=t4(29), rs2=t3(28)
  // encoding: 0x41ce8533
  constexpr char INST_SUB_A0_T4_T3[] = "\x33\x85\xce\x41";

  AddInstructionToCodePage(codepage_no, INST_FENCE, 4);
  AddInstructionToCodePage(codepage_no, INST_RDCYCLE_T4, 4);
  AddInstructionToCodePage(codepage_no, INST_FENCE, 4);
  // Calculate elapsed time: a0 = t4 - t3
  AddInstructionToCodePage(codepage_no, INST_SUB_A0_T4_T3, 4);

#else
  // x86: rdtscp/rdpru + sub
  constexpr char INST_XOR_EAX_EAX_CPUID[] = "\x31\xc0\x0f\xa2";
  constexpr char INST_SUB_RAX_R10[] = "\x4c\x29\xd0";
  // note that we can use R11 as it is caller-saved
  constexpr char INST_MOV_R11_RAX[] = "\x49\x89\xc3";

#if defined(INTEL)
  constexpr char INST_RDTSCP[] = "\x0f\x01\xf9";
  AddInstructionToCodePage(codepage_no, INST_RDTSCP, 3);
#elif defined(AMD)
  // for AMD we use RDPRU to read the APERF register which makes a more stable timer than RDTSC
  constexpr char INST_MFENCE[] = "\x0f\xae\xf0";
  constexpr char INST_MOV_ECX_1_RDPRU[] = "\xb9\x01\x00\x00\x00\x0f\x01\xfd";
  AddInstructionToCodePage(codepage_no, INST_MFENCE, 3);
  AddInstructionToCodePage(codepage_no, INST_XOR_EAX_EAX_CPUID, 4);
  AddInstructionToCodePage(codepage_no, INST_MOV_ECX_1_RDPRU, 8);
#endif
  AddInstructionToCodePage(codepage_no, INST_SUB_RAX_R10, 3);
  AddInstructionToCodePage(codepage_no, INST_MOV_R11_RAX, 3);
  AddInstructionToCodePage(codepage_no, INST_XOR_EAX_EAX_CPUID, 4);
#endif
}

void Executor::AddInstructionToCodePage(int codepage_no,
                                          const char* instruction_bytes,
                                          size_t instruction_length) {
  size_t page_idx = code_pages_last_written_index_[codepage_no];
  if (page_idx + instruction_length >= kPagesize) {
    std::stringstream sstream;
    sstream << "Problematic code page is at address 0x"
            << std::hex << reinterpret_cast<int64_t>(execution_code_pages_[codepage_no]);
    LOG_DEBUG(sstream.str());
    LOG_ERROR("Generated code exceeds page boundary");
    std::abort();
  }

  assert(codepage_no < static_cast<int>(execution_code_pages_.size()));
  memcpy(execution_code_pages_[codepage_no] + page_idx, instruction_bytes, instruction_length);
  code_pages_last_written_index_[codepage_no] = page_idx + instruction_length;
}

void Executor::AddInstructionToCodePage(int codepage_no,
                                          const byte_array& instruction_bytes) {
  size_t page_idx = code_pages_last_written_index_[codepage_no];
  if (page_idx + instruction_bytes.size() >= kPagesize) {
    std::stringstream sstream;
    sstream << "Problematic code page is at address 0x"
      << std::hex << reinterpret_cast<int64_t>(execution_code_pages_[codepage_no]);
    LOG_DEBUG(sstream.str());
    LOG_ERROR("Generated code exceeds page boundary (" +
      std::to_string(page_idx + instruction_bytes.size()) + "/" + std::to_string(kPagesize) + ")");
    std::abort();
  }

  size_t new_page_idx = page_idx;
  assert(codepage_no < static_cast<int>(execution_code_pages_.size()));
  for (std::byte b : instruction_bytes) {
    execution_code_pages_[codepage_no][new_page_idx] = std::to_integer<int>(b);
    new_page_idx++;
  }
  code_pages_last_written_index_[codepage_no] = new_page_idx;
}

void Executor::MakeTimerResultReturnValue(int codepage_no) {
#if defined(RISCV)
  // RISC-V: Result is already in a0 from AddTimerEndToCodePage (sub a0, t1, t0)
  // Nothing to do - a0 is the return value register in RISC-V calling convention
  (void)codepage_no;  // Suppress unused parameter warning
#else
  // x86: Move result from R11 to RAX (return value register)
  constexpr char MOV_RAX_R11[] = "\x4c\x89\xd8";
  assert(code_pages_last_written_index_[codepage_no] + 3 < kPagesize);

  AddInstructionToCodePage(codepage_no, MOV_RAX_R11, 3);
#endif
}

byte_array Executor::CreateSequenceOfNOPs(size_t length) {
  byte_array nops;

#if defined(RISCV)
  // RISC-V: c.nop is 2 bytes (0x01, 0x00 in little-endian)
  // Create NOPs to match or exceed the requested length
  // Using 4-byte NOP (addi x0, x0, 0 = 0x00000013) for better alignment
  constexpr unsigned char INST_NOP_4BYTE[] = {0x13, 0x00, 0x00, 0x00};
  size_t nops_needed = (length + 3) / 4;  // Round up to 4-byte boundary
  for (size_t i = 0; i < nops_needed; i++) {
    for (size_t j = 0; j < 4; j++) {
      nops.push_back(std::byte{INST_NOP_4BYTE[j]});
    }
  }
#else
  // x86: NOP is 1 byte (0x90)
  constexpr auto INST_NOP_AS_DECIMAL = static_cast<unsigned char>(0x90);
  std::byte nop_byte{INST_NOP_AS_DECIMAL};
  for (size_t i = 0; i < length; i++) {
    nops.push_back(nop_byte);
  }
#endif

  return nops;
}

//
// fault handling logic
//
static jmp_buf fault_handler_jump_buf;

// Fault counters
static int sigsegv_no = 0;
static int sigfpe_no = 0;
static int sigill_no = 0;
static int sigtrap_no = 0;
static int sigbus_no = 0;

void Executor::PrintFaultCount() {
  std::cout << "=== Faultcounters of Executor ===" << std::endl
            << "\tSIGSEGV: " << sigsegv_no << std::endl
            << "\tSIGFPE: " << sigfpe_no << std::endl
            << "\tSIGILL: " << sigill_no << std::endl
            << "\tSIGTRAP: " << sigtrap_no << std::endl
            << "\tSIGBUS: " << sigbus_no << std::endl
            << "=================================" << std::endl;
}

void Executor::FaultHandler(int sig) {
  // NOTE: this function and Executor::ExecuteCodePage must both be static functions
  //       for the signal handling + jmp logic to work
  switch (sig) {
    case SIGSEGV:sigsegv_no++;
      break;
    case SIGFPE:sigfpe_no++;
      break;
    case SIGILL:sigill_no++;
      break;
    case SIGTRAP:sigtrap_no++;
      break;
    case SIGBUS:sigbus_no++;
      break;
    default:std::abort();
  }

  // jump back to the previously stored fallback point
  longjmp(fault_handler_jump_buf, 1);
}

template<size_t size>
void Executor::RegisterFaultHandler(std::array<int, size> signals_to_handle) {
  for (int sig : signals_to_handle) {
    signal(sig, Executor::FaultHandler);
  }
}

template<size_t size>
void Executor::UnregisterFaultHandler(std::array<int, size> signals_to_handle) {
  for (int sig : signals_to_handle) {
    signal(sig, SIG_DFL);
  }
}

__attribute__((no_sanitize("address")))
int Executor::ExecuteCodePage(void* codepage, uint64_t* cycles_elapsed) {
  /// NOTE: this function and Executor::FaultHandler must both be static functions
  ///       for the signal handling + jmp logic to work


#if DEBUGMODE == 1
  // list of signals that we catch and throw as errors
  // (without DEBUGMODE the array is defined in the error case)
#if defined(RISCV)
  std::array<int, 5> signals_to_handle = {SIGSEGV, SIGILL, SIGFPE, SIGTRAP, SIGBUS};
#else
  std::array<int, 4> signals_to_handle = {SIGSEGV, SIGILL, SIGFPE, SIGTRAP};
#endif
  // register fault handler (if not in debugmode we do this in constructor/destructor as
  //    this has a huge impact on the runtime)
  RegisterFaultHandler<signals_to_handle.size()>(signals_to_handle);
#endif

  if (!setjmp(fault_handler_jump_buf)) {
#if defined(RISCV)
    // RISC-V requires fence.i to synchronize instruction cache after modifying code
    // Without this, the CPU may execute stale instructions from I-cache
    asm volatile("fence.i" ::: "memory");
#endif
    // jump to codepage
    uint64_t cycle_diff = ((uint64_t(*)()) codepage)();
    // set return argument
    *cycles_elapsed = cycle_diff;

#if DEBUGMODE == 1
    // unregister signal handler (if not in debugmode we do this in constructor/destructor as
    // this has a huge impact on the runtime)
    UnregisterFaultHandler<signals_to_handle.size()>(signals_to_handle);
#endif

    return 0;
  } else {
    // if we reach this; the code has caused a fault

    // unmask the signal again as we reached this point directly from the signal handler
#if DEBUGMODE == 0
    // only allocate the array in case of an error to safe execution time
    // list of signals that we catch and throw as errors
#if defined(RISCV)
    std::array<int, 5> signals_to_handle = {SIGSEGV, SIGILL, SIGFPE, SIGTRAP, SIGBUS};
#else
    std::array<int, 4> signals_to_handle = {SIGSEGV, SIGILL, SIGFPE, SIGTRAP};
#endif
#endif
    sigset_t signal_set;
    sigemptyset(&signal_set);
    for (int sig : signals_to_handle) {
      sigaddset(&signal_set, sig);
    }
    sigprocmask(SIG_UNBLOCK, &signal_set, nullptr);

#if DEBUGMODE == 1
    // unregister signal handler (if not in debugmode we do this in constructor/destructor as
    // this has a huge impact on the runtime)
    UnregisterFaultHandler<signals_to_handle.size()>(signals_to_handle);
#endif

    // report that we crashed
    *cycles_elapsed = -1;
    return 1;
  }
}

}  // namespace osiris
