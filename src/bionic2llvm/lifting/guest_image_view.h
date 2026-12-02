#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace mali_bionic {

/// Read-only view of a loaded AArch64 guest binary (ET_DYN .so or ET_REL .ko).
/// Decouples AArch64ToLLVMIRLiftingPass from format-specific ELF segment/section
/// layouts so both userspace shared objects and Linux kernel modules share the
/// exact same instruction-lifting and CFG-recovery core.
class AArch64GuestImageView {
public:
    virtual ~AArch64GuestImageView() = default;

    /// Reads the 32-bit little-endian instruction word at guest address `pc`,
    /// transparently resolving any target-specific linker veneers (e.g.
    /// Cortex-A53 Erratum 843419 stubs in userspace DDKs).
    virtual uint32_t readInsn(uint64_t pc) const = 0;

    /// Returns the byte extent of the function starting at `faddr` (0 if unknown).
    virtual uint64_t getFuncExtent(uint64_t faddr) const = 0;

    /// Returns the starting address of the function containing `addr` (0 if unknown).
    virtual uint64_t findFuncStart(uint64_t addr) const = 0;

    /// Returns the symbol name for `faddr`, or an empty string if unnamed.
    virtual std::string getFuncName(uint64_t faddr) const = 0;

    /// Recovers switch-case target addresses for an indirect branch (`BR Xn`) at `pc`.
    virtual std::vector<uint64_t> detectJumpTable(
        uint64_t faddr, uint64_t end_addr, uint64_t pc,
        const std::vector<uint64_t> &sorted_leaders,
        const std::map<uint64_t, std::vector<uint64_t>> &preds) const = 0;

    /// Reads `size` bytes from an immutable PC-relative literal pool address.
    /// Returns true if the bytes were populated from the static image; false
    /// instructs the lifter to emit a runtime guest memory load instead.
    virtual bool readLiteralBytes(uint64_t va, void *out, size_t size) const {
        (void)va; (void)out; (void)size;
        return false;
    }
};

} // namespace mali_bionic
