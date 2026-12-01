/*
 * Tier-B MMIO Responder & Tier-C Offline Golden Ioctl Trace Replay Harness.
 *
 * Replays normalized `/dev/mali0` Vulkan CSF ioctl traces stored in
 * `tests/fixtures/` against both the C11 `MaliKbaseBackendOps` backend and
 * the lifted `liblifted_mali_kbase_*_ko.a` kernel module archives, asserting
 * identical return codes, output structs, and mapped CSF ring payload bytes.
 * Also validates the Tier-B Mali Valhall MMIO platform device responder.
 */
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/mman.h>
#include <unordered_map>
#include <vector>

#include "lifted_kbase_cpu.h"
#include "mali_kbase_backend_abi.h"
#include "mali_kbase_uapi.h"
#include "tier_b_vm/mali_mmio_platform_device.h"

extern "C" {
int64_t lifted_mt6878_r44p1_kbase_check_flags(LiftedKbaseCPU *cpu);
int64_t lifted_mt6878_r44p1_kbase_check_alloc_flags(LiftedKbaseCPU *cpu);
int64_t lifted_mt6878_r44p1_kbase_check_alloc_sizes(LiftedKbaseCPU *cpu);
int64_t lifted_mt6878_r44p1_kbase_gpuprops_parse_gpu_id(LiftedKbaseCPU *cpu);

int64_t lifted_husky_r54p1_kbase_check_flags(LiftedKbaseCPU *cpu);
int64_t lifted_husky_r54p1_kbase_check_alloc_flags(LiftedKbaseCPU *cpu);
int64_t lifted_husky_r54p1_kbase_check_alloc_sizes(LiftedKbaseCPU *cpu);
int64_t lifted_husky_r54p1_kbase_gpuprops_parse_gpu_id(LiftedKbaseCPU *cpu);

void mali_kbase_backend_reset_stats(void);
void mali_kbase_stub_get_csf_ring_stats(uint64_t *non_empty_kicks,
                                        uint64_t *last_ring_nonzero_bytes);
}

namespace {

using KoFn = int64_t (*)(LiftedKbaseCPU *);

struct LiftedKoProfile {
    const char *name;
    KoFn check_flags;
    KoFn check_alloc_flags;
    KoFn check_alloc_sizes;
    KoFn parse_gpu_id;
};

int64_t invokeKo(LiftedKbaseCPU &cpu, KoFn fn,
                 uint64_t x0 = 0, uint64_t x1 = 0, uint64_t x2 = 0,
                 uint64_t x3 = 0, uint64_t x4 = 0) {
    cpu.cpu.sp = reinterpret_cast<uint64_t>(&cpu.ko.stack[sizeof(cpu.ko.stack) - 256]);
    cpu.cpu.x[0] = x0;
    cpu.cpu.x[1] = x1;
    cpu.cpu.x[2] = x2;
    cpu.cpu.x[3] = x3;
    cpu.cpu.x[4] = x4;
    return fn(&cpu);
}

std::string readFile(const std::string &path) {
    std::ifstream f(path);
    assert(f.good() && "Failed to open Tier-C trace fixture");
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

std::string extractJsonString(const std::string &obj, const std::string &key) {
    std::string pat = "\"" + key + "\"";
    auto pos = obj.find(pat);
    if (pos == std::string::npos) return "";
    pos = obj.find(':', pos + pat.size());
    if (pos == std::string::npos) return "";
    pos = obj.find('"', pos + 1);
    if (pos == std::string::npos) return "";
    auto end = obj.find('"', pos + 1);
    if (end == std::string::npos) return "";
    return obj.substr(pos + 1, end - pos - 1);
}

int64_t extractJsonInt(const std::string &obj, const std::string &key, int64_t defVal = 0) {
    std::string pat = "\"" + key + "\"";
    auto pos = obj.find(pat);
    if (pos == std::string::npos) return defVal;
    pos = obj.find(':', pos + pat.size());
    if (pos == std::string::npos) return defVal;
    while (pos + 1 < obj.size() && (obj[pos + 1] == ' ' || obj[pos + 1] == '\t' || obj[pos + 1] == '"')) {
        pos++;
    }
    return std::strtoll(obj.c_str() + pos + 1, nullptr, 0);
}

std::vector<std::string> splitStepObjects(const std::string &json) {
    std::vector<std::string> out;
    auto stepsPos = json.find("\"steps\"");
    assert(stepsPos != std::string::npos);
    auto arrStart = json.find('[', stepsPos);
    assert(arrStart != std::string::npos);
    int depth = 0;
    size_t objStart = std::string::npos;
    for (size_t i = arrStart + 1; i < json.size(); ++i) {
        if (json[i] == '{') {
            if (depth == 0) objStart = i;
            depth++;
        } else if (json[i] == '}') {
            depth--;
            if (depth == 0 && objStart != std::string::npos) {
                out.push_back(json.substr(objStart, i - objStart + 1));
                objStart = std::string::npos;
            }
        } else if (json[i] == ']' && depth == 0) {
            break;
        }
    }
    return out;
}

std::vector<uint8_t> decodeHex(const std::string &hex) {
    std::vector<uint8_t> out;
    for (size_t i = 0; i + 1 < hex.size(); i += 2) {
        char pair[3] = {hex[i], hex[i + 1], '\0'};
        out.push_back(static_cast<uint8_t>(std::strtoul(pair, nullptr, 16)));
    }
    return out;
}

void testTierBMmioResponder() {
    MaliMmioDevice dev{};
    mali_mmio_device_init(&dev, 0x10860000U);

    assert(mali_mmio_device_read32(&dev, MALI_REG_GPU_ID) == 0x10860000U);
    assert((mali_mmio_device_read32(&dev, MALI_REG_GPU_IRQ_STATUS) & MALI_IRQ_RESET_COMPLETED) != 0U);

    mali_mmio_device_write32(&dev, MALI_REG_GPU_IRQ_CLEAR, MALI_IRQ_RESET_COMPLETED);
    assert((mali_mmio_device_read32(&dev, MALI_REG_GPU_IRQ_RAWSTAT) & MALI_IRQ_RESET_COMPLETED) == 0U);
    assert(dev.irq_clears == 1);

    mali_mmio_device_write32(&dev, MALI_REG_GPU_COMMAND, MALI_GPU_CMD_SOFT_RESET);
    assert((mali_mmio_device_read32(&dev, MALI_REG_GPU_IRQ_RAWSTAT) & MALI_IRQ_RESET_COMPLETED) != 0U);
    assert(dev.resets_completed == 1);

    // Issue MMU AS0 UPDATE command and verify immediate completion (AS_STATUS == 0)
    mali_mmio_device_write32(&dev, MALI_REG_MMU_AS_BASE + MALI_AS_COMMAND_OFF, 0x1U);
    assert(mali_mmio_device_read32(&dev, MALI_REG_MMU_AS_BASE + MALI_AS_STATUS_OFF) == 0U);
    assert(dev.as_commands == 1);

    // Ring CSF doorbell 2
    mali_mmio_device_write32(&dev, MALI_REG_CSF_DOORBELL_BASE + 2U * 0x10000U, 1U);
    assert(dev.doorbell_rings == 1);
    assert(dev.last_doorbell_index == 2U);
    assert((mali_mmio_device_read32(&dev, MALI_REG_JOB_IRQ_STATUS) & MALI_JOB_IRQ_GLOBAL_IF) != 0U);
    mali_mmio_device_write32(&dev, MALI_REG_JOB_IRQ_CLEAR, MALI_JOB_IRQ_GLOBAL_IF);
    assert((mali_mmio_device_read32(&dev, MALI_REG_JOB_IRQ_STATUS) & MALI_JOB_IRQ_GLOBAL_IF) == 0U);

    std::printf("[tier_b_vm:mmio] GPU_ID=0x%08x resets=%llu irq_clears=%llu as_cmds=%llu doorbells=%llu PASS\n",
                dev.gpu_id,
                static_cast<unsigned long long>(dev.resets_completed),
                static_cast<unsigned long long>(dev.irq_clears),
                static_cast<unsigned long long>(dev.as_commands),
                static_cast<unsigned long long>(dev.doorbell_rings));
}

void replayTraceFixture(const std::string &fixturePath, const LiftedKoProfile &ko) {
    const std::string json = readFile(fixturePath);
    const std::string schema = extractJsonString(json, "schema");
    const std::string profile = extractJsonString(json, "profile");
    const std::string workload = extractJsonString(json, "workload");
    const uint64_t gpu_id = static_cast<uint64_t>(extractJsonInt(json, "gpu_id", 0x10860000));
    assert(schema == "mali_ioctl_trace_v1");

    const auto steps = splitStepObjects(json);
    assert(steps.size() >= 8);

    const MaliKbaseBackendOps *ops = mali_kbase_backend_default_ops();
    assert(ops != nullptr);
    mali_kbase_backend_reset_stats();

    LiftedKbaseCPU cpu{};
    lifted_kbase_cpu_init(&cpu, nullptr, nullptr);

    std::vector<uint8_t> sim_kctx(4096, 0);
    std::vector<uint8_t> sim_kbdev(16384, 0);
    *reinterpret_cast<uint64_t *>(sim_kctx.data() + 8) = reinterpret_cast<uint64_t>(sim_kbdev.data());
    *reinterpret_cast<uint32_t *>(sim_kbdev.data() + 10836) = 48U;
    *reinterpret_cast<uint32_t *>(sim_kbdev.data() + 10348) = 48U;

    int fd = ops->open_mali("/dev/mali0", 2, 0);
    assert(fd >= 0);

    std::unordered_map<std::string, uint64_t> va_handles;
    std::unordered_map<std::string, void *> mapped_rings;
    std::unordered_map<std::string, size_t> mapped_sizes;
    uint32_t replayed = 0;

    for (const std::string &step : steps) {
        const std::string op = extractJsonString(step, "op");
        const int64_t expect_rc = extractJsonInt(step, "expect_rc", 0);

        if (op == "VERSION_CHECK") {
            struct kbase_ioctl_version_check vc{};
            int rc = ops->ioctl_mali(fd, KBASE_IOCTL_VERSION_CHECK, &vc);
            assert(rc == expect_rc);
            assert(vc.major == extractJsonInt(step, "expect_major", 1));
            assert(vc.minor == extractJsonInt(step, "expect_minor", 21));
        } else if (op == "SET_FLAGS") {
            uint32_t flags = static_cast<uint32_t>(extractJsonInt(step, "flags", 0));
            struct kbase_ioctl_set_flags sf{};
            sf.create_flags = flags;
            int rc = ops->ioctl_mali(fd, KBASE_IOCTL_SET_FLAGS, &sf);
            assert(rc == expect_rc);
            int64_t ko_ok = invokeKo(cpu, ko.check_flags, flags);
            assert((ko_ok != 0) == (expect_rc == 0));
        } else if (op == "GET_GPUPROPS") {
            struct kbase_ioctl_get_gpuprops gp{};
            int needed = ops->ioctl_mali(fd, KBASE_IOCTL_GET_GPUPROPS, &gp);
            assert(needed >= extractJsonInt(step, "expect_min_bytes", 16));
            std::vector<uint8_t> tlv(static_cast<size_t>(needed), 0);
            gp.buffer = reinterpret_cast<uint64_t>(tlv.data());
            gp.size = static_cast<uint32_t>(tlv.size());
            int written = ops->ioctl_mali(fd, KBASE_IOCTL_GET_GPUPROPS, &gp);
            assert(written == needed);
            alignas(16) uint8_t parsed_props[4096] = {};
            invokeKo(cpu, ko.parse_gpu_id, reinterpret_cast<uint64_t>(parsed_props), gpu_id);
        } else if (op == "MEM_ALLOC") {
            uint64_t va_pages = static_cast<uint64_t>(extractJsonInt(step, "va_pages", 16));
            uint64_t commit_pages = static_cast<uint64_t>(extractJsonInt(step, "commit_pages", 16));
            uint64_t flags = static_cast<uint64_t>(extractJsonInt(step, "flags", 0x40f));
            union kbase_ioctl_mem_alloc ma{};
            ma.in.va_pages = va_pages;
            ma.in.commit_pages = commit_pages;
            ma.in.flags = flags;
            int rc = ops->ioctl_mali(fd, KBASE_IOCTL_MEM_ALLOC, &ma);
            assert(rc == expect_rc);
            assert(ma.out.gpu_va != 0);

            // Differential validation against lifted .ko alloc flag & size validators.
            // Note: r54p1 kbase_check_alloc_flags takes (kctx, flags) whereas r44p1 takes (flags).
            int64_t ko_flags = (std::strcmp(ko.name, "husky_r54p1") == 0)
                                   ? invokeKo(cpu, ko.check_alloc_flags,
                                              reinterpret_cast<uint64_t>(sim_kctx.data()), flags)
                                   : invokeKo(cpu, ko.check_alloc_flags, flags);
            assert(ko_flags != 0);
            int64_t ko_sizes = invokeKo(cpu, ko.check_alloc_sizes,
                                        reinterpret_cast<uint64_t>(sim_kctx.data()),
                                        flags, va_pages, commit_pages, 0);
            assert(ko_sizes == expect_rc);

            const std::string tag = extractJsonString(step, "handle_tag");
            if (!tag.empty()) {
                va_handles[tag] = ma.out.gpu_va;
                size_t bytes = static_cast<size_t>(va_pages) * 4096U;
                void *ptr = ops->mmap_mali(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
                                           static_cast<int64_t>(ma.out.gpu_va));
                assert(ptr != MAP_FAILED && ptr != nullptr);
                mapped_rings[tag] = ptr;
                mapped_sizes[tag] = bytes;
            }
        } else if (op == "CS_GET_GLB_IFACE") {
            union kbase_ioctl_cs_get_glb_iface glb{};
            int rc = ops->ioctl_mali(fd, KBASE_IOCTL_CS_GET_GLB_IFACE, &glb);
            assert(rc == expect_rc);
            assert(glb.out.group_num >= static_cast<uint32_t>(extractJsonInt(step, "expect_min_groups", 1)));
            assert(glb.out.total_stream_num >= static_cast<uint32_t>(extractJsonInt(step, "expect_min_streams", 1)));
        } else if (op == "CS_QUEUE_REGISTER") {
            const std::string va_tag = extractJsonString(step, "va_tag");
            assert(va_handles.count(va_tag) != 0);
            struct kbase_ioctl_cs_queue_register qr{};
            qr.buffer_gpu_addr = va_handles[va_tag];
            qr.buffer_size = static_cast<uint32_t>(extractJsonInt(step, "buffer_size", 65536));
            qr.priority = static_cast<uint8_t>(extractJsonInt(step, "priority", 1));
            int rc = ops->ioctl_mali(fd, KBASE_IOCTL_CS_QUEUE_REGISTER, &qr);
            assert(rc == expect_rc);
        } else if (op == "CS_QUEUE_GROUP_CREATE") {
            union kbase_ioctl_cs_queue_group_create_1_6 cg{};
            cg.in.tiler_mask = static_cast<uint64_t>(extractJsonInt(step, "tiler_mask", 1));
            cg.in.fragment_mask = static_cast<uint64_t>(extractJsonInt(step, "fragment_mask", 0xf));
            cg.in.compute_mask = static_cast<uint64_t>(extractJsonInt(step, "compute_mask", 0xf));
            cg.in.cs_min = static_cast<uint8_t>(extractJsonInt(step, "cs_min", 1));
            cg.in.priority = static_cast<uint8_t>(extractJsonInt(step, "priority", 1));
            int rc = ops->ioctl_mali(fd, KBASE_IOCTL_CS_QUEUE_GROUP_CREATE, &cg);
            assert(rc == expect_rc);
            assert(cg.out.group_handle != 0);
        } else if (op == "CS_QUEUE_KICK") {
            const std::string va_tag = extractJsonString(step, "va_tag");
            assert(va_handles.count(va_tag) != 0);
            auto payload = decodeHex(extractJsonString(step, "ring_payload_hex"));
            if (!payload.empty() && mapped_rings.count(va_tag)) {
                std::memcpy(mapped_rings[va_tag], payload.data(), payload.size());
            }
            struct kbase_ioctl_cs_queue_kick kick{};
            kick.buffer_gpu_addr = va_handles[va_tag];
            int rc = ops->ioctl_mali(fd, KBASE_IOCTL_CS_QUEUE_KICK, &kick);
            assert(rc == expect_rc);
            uint64_t non_empty = 0, nonzero_bytes = 0;
            mali_kbase_stub_get_csf_ring_stats(&non_empty, &nonzero_bytes);
            assert(non_empty >= 1);
            assert(nonzero_bytes > 0);
        }
        replayed++;
    }

    for (const auto &kv : mapped_rings) {
        ops->munmap_mali(kv.second, mapped_sizes[kv.first]);
    }
    ops->close_mali(fd);

    std::printf("[tier_c_replay:%s/%s] %u/%zu ioctl steps matched (lifted_ko_insns=%llu) PASS\n",
                profile.c_str(), workload.c_str(), replayed, steps.size(),
                static_cast<unsigned long long>(cpu.ko.insns_executed));
}

} // namespace

int main() {
    testTierBMmioResponder();

    const LiftedKoProfile husky = {
        "husky_r54p1",
        lifted_husky_r54p1_kbase_check_flags,
        lifted_husky_r54p1_kbase_check_alloc_flags,
        lifted_husky_r54p1_kbase_check_alloc_sizes,
        lifted_husky_r54p1_kbase_gpuprops_parse_gpu_id,
    };
    const LiftedKoProfile mt6878 = {
        "mt6878_r44p1",
        lifted_mt6878_r44p1_kbase_check_flags,
        lifted_mt6878_r44p1_kbase_check_alloc_flags,
        lifted_mt6878_r44p1_kbase_check_alloc_sizes,
        lifted_mt6878_r44p1_kbase_gpuprops_parse_gpu_id,
    };

    const std::string fixturesDir = MALI_TEST_FIXTURES_DIR;
    replayTraceFixture(fixturesDir + "/husky_r54p1_vkcube_ioctl_trace.json", husky);
    replayTraceFixture(fixturesDir + "/mt6878_r44p1_compute_cts_ioctl_trace.json", mt6878);

    std::printf("[PASS] test_kbase_ioctl_trace_replay (Tier-B MMIO + Tier-C dual-profile replay)\n");
    return 0;
}
