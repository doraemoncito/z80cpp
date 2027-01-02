#ifndef Z80_MEMORY_TRACKER_H
#define Z80_MEMORY_TRACKER_H

// Opt-in, consumer-side dynamic code/data memory tracker (Spectrum-Analyser
// style). It is core-independent: it works on raw uint16_t addresses and does
// NOT include z80.h, so a machine can wire it without touching the integration
// contract. A machine that owns a MemoryTracker calls the on* hooks from its
// public *Impl bus methods (fetchOpcode/peek8/peek16/poke8/poke16); a machine
// that never constructs a tracker pays nothing, because the tracker has no
// global or static mutable state and every hook body is only instantiated when
// it is actually called.
//
// Classification model ("current instruction window"):
//   * Every opcode fetch opens/extends knowledge of the instruction being run.
//     A built-in decode table (plus a small prefix state machine mirroring the
//     core's real behaviour) gives the instruction length; the bytes of the
//     instruction -- opcode and operands alike -- are tagged as code. The core
//     reads operand bytes with peek8/peek16 at REG_PC and never with
//     fetchOpcode, so operand bytes can only become code through this table;
//     they are tagged proactively from the table, not by observing the reads.
//   * Prefix handling mirrors the core: each DD/FD byte is its own fetchOpcode
//     M1 call (the core carries it across execute() calls in pendingPrefix),
//     the ED sub-opcode is the next fetchOpcode, and the CB sub-opcode is the
//     next fetchOpcode. Each prefix byte is tagged code at its own fetch. A
//     DD/FD-prefixed CB instruction (DD CB d op) reads its displacement and
//     sub-opcode with peek8, not fetchOpcode; the table still spans them so
//     they are classified code.
//   * Reads and writes that fall outside the current instruction window are
//     tagged as data. A write to an address that is (or becomes) code sets the
//     self-modifying-code (SMC) flag for that address.
//   * Every observed byte (fetch, each peek byte, each poke byte) advances a
//     global access counter and stores that counter as the address's
//     last-access stamp; a stamp of 0 means "never touched".
//
// Branch semantics: the tracker decodes the kind of the most recently fetched
// terminal instruction (JR/DJNZ/JP/CALL/RST/RET or none) and, when the target
// is observable from operand bytes the machine passes to the hooks, captures
// it (absolute nn for JP/CALL via the peek16 value, relative displacement for
// JR/DJNZ via the peek8 value, fixed vector for RST). Taken branch targets are
// discovered implicitly because every executed target is subsequently fetched.
//
// Decode-table coverage (honest statement):
//   * The main 0x00-0xFF table is exact: 16-bit-operand opcodes are length 3,
//     8-bit-operand and relative-jump opcodes are length 2, everything else is
//     length 1.
//   * DD/FD-prefixed opcodes reuse the main lengths, plus one extra byte for
//     the (IX+d)/(IY+d) displacement forms and length 3 for the DD/FD CB form.
//     The displacement-form set is best effort.
//   * CB sub-instructions are uniformly two bytes (CB + sub-opcode, no
//     operands). ED sub-instructions are length 1 except the eight
//     LD (nn),rr / LD rr,(nn) forms, which are length 3.
//   * Unknown or prefix-edge encodings fall back to a conservative length of 1
//     with the window closed after the opcode byte, so a mis-decoded instruction
//     cannot corrupt the classification of later bytes.
//
// Known misclassification risks (inherent to a heuristic tracker):
//   * A data access that lands inside the current instruction's operand span is
//     classified as code (e.g. LD (nn),HL whose nn overlaps the instruction's
//     own bytes, or a stack push that lands inside the window).
//   * Unknown/edge opcodes use the conservative length-1 fallback, so their
//     (unrecognised) operand bytes may be classified as data.
//   * The HALT refresh fetch and the NMI discarded-M1 fetch also go through
//     fetchOpcode at the current PC; this only re-tags bytes that are already
//     code and is harmless.
//   * Stack push/pop bytes and IM2 vector-table reads are classified as data by
//     design. SMC detection may therefore fire legitimately if the stack (or a
//     vector table) overlaps code.
//
// Per-tracker footprint (fixed, allocated only when a tracker is constructed):
//   three 64K bitsets (code/data/SMC) = 3 x 8 KiB = 24 KiB, plus a 64K
//   uint64_t last-access stamp array = 512 KiB, plus a handful of scalars.
//   Roughly 536 KiB per tracker. There is no per-access allocation.

#include <array>
#include <bitset>
#include <cstdint>

#include "z80_types.h"

// Dynamic code/data/SMC classification for one emulated 64K address space.
class MemoryTracker {
  public:
    // Branch semantics of the most recently fetched terminal instruction.
    enum class BranchKind : uint8_t {
        None, // not a branch (or not yet decoded)
        Jr,   // JR / conditional JR
        Djnz, // DJNZ
        Jp,   // JP (absolute or indirect)
        Call, // CALL (absolute)
        Rest, // RST n
        Ret,  // RET / conditional RET
    };

    // ---- Hooks: call these from the machine's *Impl bus methods. ----

    // Opcode fetch (M1). The machine passes the byte it is about to return.
    void onFetchOpcode(uint16_t address, uint8_t opcode) {
        noteAccess(address);
        // Every fetched byte is code: the terminal opcode here, or a prefix
        // byte (DD/FD/CB/ED) whose operand span is opened by the matching
        // terminal fetch. Tagging here guarantees prefix bytes are never left
        // unclassified even though they open no window of their own.
        codeBits_.set(address);
        switch (prefixState_) {
            case PrefixState::None:
                handleMainFetch(address, opcode);
                break;
            case PrefixState::IndexPrefix:
                handleIndexFetch(address, opcode);
                break;
            case PrefixState::CbPrefix:
                handleCbFetch(address);
                break;
            case PrefixState::EdPrefix:
                handleEdFetch(address, opcode);
                break;
        }
    }

    // 8-bit read. The machine passes the byte it read (used only to capture a
    // relative branch displacement).
    void onPeek8(uint16_t address, uint8_t value) {
        noteAccess(address);
        classifyRead(address);
        captureRelativeTarget(address, value);
    }

    // 16-bit read. Covers address and address+1; the value is used only to
    // capture an absolute branch target.
    void onPeek16(uint16_t address, uint16_t value) {
        noteAccess(address);
        classifyRead(address);
        captureAbsoluteTarget(address, value);
        const auto highByte = static_cast<uint16_t>(address + 1);
        noteAccess(highByte);
        classifyRead(highByte);
    }

    // 8-bit write.
    void onPoke8(uint16_t address) {
        noteAccess(address);
        classifyWrite(address);
    }

    // 16-bit write. Covers address and address+1.
    void onPoke16(uint16_t address) {
        noteAccess(address);
        classifyWrite(address);
        const auto highByte = static_cast<uint16_t>(address + 1);
        noteAccess(highByte);
        classifyWrite(highByte);
    }

    // ---- Query API. ----

    Z80_NODISCARD bool isCode(uint16_t address) const {
        return codeBits_.test(address);
    }

    Z80_NODISCARD bool isData(uint16_t address) const {
        return dataBits_.test(address);
    }

    Z80_NODISCARD bool isSMC(uint16_t address) const {
        return smcBits_.test(address);
    }

    // Last-access stamp (0 means never accessed).
    Z80_NODISCARD uint64_t lastAccess(uint16_t address) const {
        return stamps_[address];
    }

    // Kind of the most recently fetched terminal instruction (None when it was
    // not a branch).
    Z80_NODISCARD BranchKind lastBranchKind() const {
        return lastBranchKind_;
    }

    // Whether the last branch's target was observable and captured.
    Z80_NODISCARD bool hasBranchTarget() const {
        return branchTargetValid_;
    }

    // Captured branch target (valid only when hasBranchTarget() is true).
    Z80_NODISCARD uint16_t branchTarget() const {
        return branchTarget_;
    }

    // Total number of observed byte accesses since the last reset().
    Z80_NODISCARD uint64_t accessCount() const {
        return accessCounter_;
    }

    // Clears every classification, stamp, counter and piece of decoder state.
    void reset() {
        codeBits_.reset();
        dataBits_.reset();
        smcBits_.reset();
        stamps_.fill(0);
        accessCounter_ = 0;
        windowStart_ = 0;
        windowLength_ = 0;
        windowActive_ = false;
        prefixState_ = PrefixState::None;
        lastBranchKind_ = BranchKind::None;
        branchTargetValid_ = false;
        branchTarget_ = 0;
        pendingBranch_ = false;
        pendingBranchRelative_ = false;
        pendingBranchAddress_ = 0;
    }

  private:
    // Prefix state of the decoder, mirroring how the core sequences fetches.
    enum class PrefixState : uint8_t {
        None,        // expecting a main opcode
        IndexPrefix, // a DD/FD byte was fetched; next fetch is its sub-opcode
        CbPrefix,    // a CB byte was fetched; next fetch is its sub-opcode
        EdPrefix,    // an ED byte was fetched; next fetch is its sub-opcode
    };

    static constexpr uint32_t kAddressSpaceSize = 0x10000;

    // ---- Decode helpers (compile-time, no runtime storage). ----

    // True for main opcodes that carry a 16-bit immediate/address operand.
    static constexpr bool hasWordOperand(uint8_t opcode) {
        switch (opcode) {
            case 0x01:
            case 0x11:
            case 0x21:
            case 0x22:
            case 0x2A:
            case 0x31:
            case 0x32:
            case 0x3A:
            case 0xC2:
            case 0xC3:
            case 0xC4:
            case 0xCA:
            case 0xCD:
            case 0xD2:
            case 0xD4:
            case 0xDA:
            case 0xDC:
            case 0xE2:
            case 0xEA:
            case 0xEC:
            case 0xF2:
            case 0xF4:
            case 0xFA:
            case 0xFC:
                return true;
            default:
                return false;
        }
    }

    // True for main opcodes that carry an 8-bit immediate (including the
    // 8-bit port byte of the 2-byte OUT (n),A / IN A,(n) forms) or a jump
    // displacement.
    static constexpr bool hasByteOperand(uint8_t opcode) {
        switch (opcode) {
            case 0x06:
            case 0x0E:
            case 0x10:
            case 0x16:
            case 0x18:
            case 0x1E:
            case 0x20:
            case 0x26:
            case 0x28:
            case 0x2E:
            case 0x30:
            case 0x36:
            case 0x38:
            case 0x3E:
            case 0xC6:
            case 0xCE:
            case 0xD3: /* OUT (n),A: 2-byte port immediate in this core */
            case 0xD6:
            case 0xDB: /* IN A,(n): 2-byte port immediate in this core */
            case 0xDE:
            case 0xE6:
            case 0xEE:
            case 0xF6:
            case 0xFE:
                return true;
            default:
                return false;
        }
    }

    // Length of a main (unprefixed) terminal instruction, from its fetch.
    static constexpr uint8_t mainLength(uint8_t opcode) {
        if (hasWordOperand(opcode)) {
            return 3;
        }
        if (hasByteOperand(opcode)) {
            return 2;
        }
        return 1;
    }

    // True for DD/FD sub-opcodes whose operand is an (IX+d)/(IY+d) memory
    // reference, which adds one displacement byte over the unprefixed form.
    static constexpr bool hasIndexDisplacement(uint8_t opcode) {
        switch (opcode) {
            case 0x34:
            case 0x35:
            case 0x36:
            case 0x46:
            case 0x4E:
            case 0x56:
            case 0x5E:
            case 0x66:
            case 0x6E:
            case 0x70:
            case 0x71:
            case 0x72:
            case 0x73:
            case 0x74:
            case 0x75:
            case 0x77:
            case 0x7E:
            case 0x86:
            case 0x8E:
            case 0x96:
            case 0x9E:
            case 0xA6:
            case 0xAE:
            case 0xB6:
            case 0xBE:
                return true;
            default:
                return false;
        }
    }

    // Length of a DD/FD-prefixed terminal instruction, from its sub-opcode fetch.
    static constexpr uint8_t indexLength(uint8_t opcode) {
        if (opcode == 0xCB) {
            // DD CB d op: sub-opcode + displacement + CB sub-opcode.
            return 3;
        }
        uint8_t length = mainLength(opcode);
        if (hasIndexDisplacement(opcode)) {
            length = static_cast<uint8_t>(length + 1);
        }
        return length;
    }

    // Length of an ED sub-instruction, from its sub-opcode fetch.
    static constexpr uint8_t edLength(uint8_t opcode) {
        switch (opcode) {
            case 0x43:
            case 0x4B:
            case 0x53:
            case 0x5B:
            case 0x63:
            case 0x6B:
            case 0x73:
            case 0x7B:
                return 3; // LD (nn),rr / LD rr,(nn)
            default:
                return 1;
        }
    }

    // Branch kind of a main terminal opcode.
    static constexpr BranchKind mainBranchKind(uint8_t opcode) {
        switch (opcode) {
            case 0x10:
                return BranchKind::Djnz;
            case 0x18:
            case 0x20:
            case 0x28:
            case 0x30:
            case 0x38:
                return BranchKind::Jr;
            case 0xC2:
            case 0xC3:
            case 0xCA:
            case 0xD2:
            case 0xDA:
            case 0xE2:
            case 0xEA:
            case 0xF2:
            case 0xFA:
            case 0xE9:
                return BranchKind::Jp;
            case 0xC4:
            case 0xCC:
            case 0xD4:
            case 0xDC:
            case 0xE4:
            case 0xEC:
            case 0xF4:
            case 0xFC:
            case 0xCD:
                return BranchKind::Call;
            case 0xC0:
            case 0xC8:
            case 0xD0:
            case 0xD8:
            case 0xE0:
            case 0xE8:
            case 0xF0:
            case 0xF8:
            case 0xC9:
                return BranchKind::Ret;
            case 0xC7:
            case 0xCF:
            case 0xD7:
            case 0xDF:
            case 0xE7:
            case 0xEF:
            case 0xF7:
            case 0xFF:
                return BranchKind::Rest;
            default:
                return BranchKind::None;
        }
    }

    // Branch kind of a DD/FD-prefixed terminal sub-opcode. Only JP (IX)/(IY)
    // is reported here. Deep edge case: this core's decodeDDFD default path
    // runs DD/FD-prefixed JR/DJNZ/RET/CALL as ordinary instructions, so those
    // prefixed branch forms are reported as None by the tracker.
    static constexpr BranchKind indexBranchKind(uint8_t opcode) {
        return (opcode == 0xE9) ? BranchKind::Jp : BranchKind::None;
    }

    // Branch kind of an ED sub-instruction (RETI/RETN behave as returns).
    static constexpr BranchKind edBranchKind(uint8_t opcode) {
        return (opcode == 0x4D || opcode == 0x5D) ? BranchKind::Ret : BranchKind::None;
    }

    // JP (HL) and JP (IX)/(IY) are 0xE9 and have no observable operand target.
    static constexpr bool isIndirectJump(uint8_t opcode) {
        return opcode == 0xE9;
    }

    // ---- Fetch handlers, one per prefix state. ----

    void handleMainFetch(uint16_t address, uint8_t opcode) {
        if (opcode == 0xDD || opcode == 0xFD) {
            prefixState_ = PrefixState::IndexPrefix;
            return;
        }
        if (opcode == 0xCB) {
            prefixState_ = PrefixState::CbPrefix;
            return;
        }
        if (opcode == 0xED) {
            prefixState_ = PrefixState::EdPrefix;
            return;
        }
        finishTerminalFetch(address, mainLength(opcode), mainBranchKind(opcode), opcode);
    }

    void handleIndexFetch(uint16_t address, uint8_t opcode) {
        if (opcode == 0xDD || opcode == 0xFD) {
            // Chained index prefix: stay in the index-prefix state.
            return;
        }
        if (opcode == 0xED) {
            // The core fetches the ED sub-opcode behind DD/FD via fetchOpcode.
            prefixState_ = PrefixState::EdPrefix;
            return;
        }
        finishTerminalFetch(address, indexLength(opcode), indexBranchKind(opcode), opcode);
    }

    void handleCbFetch(uint16_t address) {
        // Every CB sub-instruction is two bytes total; from the sub-opcode the
        // remaining span is just the sub-opcode byte itself, and CB has no
        // branches, so the instruction contributes code but no branch semantics.
        prefixState_ = PrefixState::None;
        openWindow(address, 1);
        resetBranchTracking(BranchKind::None);
    }

    void handleEdFetch(uint16_t address, uint8_t opcode) {
        prefixState_ = PrefixState::None;
        finishTerminalFetch(address, edLength(opcode), edBranchKind(opcode), opcode);
    }

    // ---- Terminal-instruction bookkeeping. ----

    // Completes a terminal (non-prefix) fetch: opens the instruction window,
    // records the branch kind and arms target capture when the target is an
    // operand the machine will pass to a later peek hook.
    void finishTerminalFetch(uint16_t address, uint8_t length, BranchKind kind, uint8_t opcode) {
        prefixState_ = PrefixState::None;
        openWindow(address, length);
        resetBranchTracking(kind);

        if (kind == BranchKind::Rest) {
            // RST vectors are fixed: 0x00, 0x08, ... 0x38.
            branchTarget_ = static_cast<uint16_t>(opcode & 0x38);
            branchTargetValid_ = true;
        } else if (kind == BranchKind::Jr || kind == BranchKind::Djnz) {
            pendingBranch_ = true;
            pendingBranchRelative_ = true;
            pendingBranchAddress_ = address;
        } else if ((kind == BranchKind::Jp || kind == BranchKind::Call) && !isIndirectJump(opcode)) {
            pendingBranch_ = true;
            pendingBranchRelative_ = false;
            pendingBranchAddress_ = address;
        }
        // Ret and indirect jumps have no observable operand target.
    }

    // Resets the branch-target state for a newly decoded terminal instruction
    // and records its kind.
    void resetBranchTracking(BranchKind kind) {
        lastBranchKind_ = kind;
        branchTargetValid_ = false;
        branchTarget_ = 0;
        pendingBranch_ = false;
        pendingBranchRelative_ = false;
        pendingBranchAddress_ = 0;
    }

    // ---- Window and classification helpers. ----

    void noteAccess(uint16_t address) {
        stamps_[address] = ++accessCounter_;
    }

    void openWindow(uint16_t start, uint8_t length) {
        windowStart_ = start;
        windowLength_ = length;
        windowActive_ = true;
        for (uint8_t offset = 0; offset < length; ++offset) {
            const auto address = static_cast<uint16_t>(start + offset);
            codeBits_.set(address);
        }
    }

    // True when address lies inside the current instruction window. uint16_t
    // subtraction wraps, so this is correct across the 0xFFFF/0x0000 boundary.
    Z80_NODISCARD bool inWindow(uint16_t address) const {
        if (!windowActive_) {
            return false;
        }
        const auto offset = static_cast<uint16_t>(address - windowStart_);
        return offset < windowLength_;
    }

    void classifyRead(uint16_t address) {
        if (inWindow(address)) {
            codeBits_.set(address);
        } else {
            dataBits_.set(address);
        }
    }

    void classifyWrite(uint16_t address) {
        if (inWindow(address)) {
            // A write landing inside the running instruction is self-modification.
            codeBits_.set(address);
            smcBits_.set(address);
        } else if (codeBits_.test(address)) {
            // A write to previously executed code is self-modification.
            smcBits_.set(address);
        } else {
            dataBits_.set(address);
        }
    }

    // Captures a relative (JR/DJNZ) target from the displacement byte the core
    // reads at pendingBranchAddress_+1.
    void captureRelativeTarget(uint16_t address, uint8_t value) {
        if (!pendingBranch_ || !pendingBranchRelative_) {
            return;
        }
        const auto operandAddress = static_cast<uint16_t>(pendingBranchAddress_ + 1);
        if (address != operandAddress) {
            return;
        }
        const auto displacement = static_cast<int8_t>(value);
        branchTarget_ = static_cast<uint16_t>(pendingBranchAddress_ + 2 + displacement);
        branchTargetValid_ = true;
        pendingBranch_ = false;
    }

    // Captures an absolute (JP/CALL nn) target from the word the core reads at
    // pendingBranchAddress_+1.
    void captureAbsoluteTarget(uint16_t address, uint16_t value) {
        if (!pendingBranch_ || pendingBranchRelative_) {
            return;
        }
        const auto operandAddress = static_cast<uint16_t>(pendingBranchAddress_ + 1);
        if (address != operandAddress) {
            return;
        }
        branchTarget_ = value;
        branchTargetValid_ = true;
        pendingBranch_ = false;
    }

    std::bitset<kAddressSpaceSize> codeBits_;
    std::bitset<kAddressSpaceSize> dataBits_;
    std::bitset<kAddressSpaceSize> smcBits_;
    std::array<uint64_t, kAddressSpaceSize> stamps_{};
    uint64_t accessCounter_{0};

    uint16_t windowStart_{0};
    uint8_t windowLength_{0};
    bool windowActive_{false};

    PrefixState prefixState_{PrefixState::None};

    BranchKind lastBranchKind_{BranchKind::None};
    bool branchTargetValid_{false};
    uint16_t branchTarget_{0};
    bool pendingBranch_{false};
    bool pendingBranchRelative_{false};
    uint16_t pendingBranchAddress_{0};
};

#endif // Z80_MEMORY_TRACKER_H
