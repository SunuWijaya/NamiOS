#include "hakios-metal/compute.hpp"

#include <algorithm>
#include <cstring>

#include "hakios-metal/a6xx.hpp"
#include "hakios-metal/command.hpp"
#include "hakios-metal/texture.hpp"

namespace hakios::metal {

namespace compute {

namespace {

using namespace a6xx;

std::string n(uint64_t v) { return std::to_string(v); }

bool refuse(std::string* why, const std::string& text) {
    *why = text;
    return false;
}

void reg(pm4::Stream& st, uint32_t r, uint32_t v) { st.registers(r, &v, 1); }

void reg64(pm4::Stream& st, uint32_t r, uint64_t a) {
    uint32_t v[2] = {uint32_t(a), uint32_t(a >> 32)};
    st.registers(r, v, 2);
}

// CP_LOAD_STATE6_FRAG with the data already in GPU memory. The block is the compute shader's (program, constants,
// IBOs) or, for the texture and sampler tables, SB6_CS_TEX, where ST6_SHADER means sampler descriptors of 16 bytes and
// ST6_CONSTANTS texture descriptors of 64 (Gallium's fd6_texture.cc:593-687 is the only reading of that double meaning).
void loadIndirect(pm4::Stream& st, a6xx_state_type type, uint32_t dstOff, uint32_t units, uint64_t from,
                  a6xx_state_block block = SB6_CS_SHADER) {
    uint32_t w[3] = {loadState6_0(dstOff, type, SS6_INDIRECT, block, units),
                     CP_LOAD_STATE6_1_EXT_SRC_ADDR(uint32_t(from)), CP_LOAD_STATE6_2_EXT_SRC_ADDR_HI(uint32_t(from >> 32))};
    st.packet(CP_LOAD_STATE6_FRAG, w, 3);
}

// CP_LOAD_STATE6_FRAG with the data in the packet (Mesa writes zeros for the two address words)
void loadDirect(pm4::Stream& st, a6xx_state_type type, uint32_t dstOff, uint32_t units, const uint32_t* data, uint32_t dwords) {
    // (GPU-51 Perf #5) Stack fast-path avoids per-load std::vector heap allocation (covers 99%+ of compute loads).
    if (dwords <= 125u) {
        uint32_t w[128];
        w[0] = loadState6_0(dstOff, type, SS6_DIRECT, SB6_CS_SHADER, units);
        w[1] = 0;
        w[2] = 0;
        if (dwords != 0) memcpy(w + 3, data, 4ull * dwords);
        st.packet(CP_LOAD_STATE6_FRAG, w, 3u + dwords);
        return;
    }
    std::vector<uint32_t> w;
    w.reserve(3 + dwords);
    w.push_back(loadState6_0(dstOff, type, SS6_DIRECT, SB6_CS_SHADER, units));
    w.push_back(0);
    w.push_back(0);
    w.insert(w.end(), data, data + dwords);
    st.packet(CP_LOAD_STATE6_FRAG, w.data(), uint32_t(w.size()));
}

void event(pm4::Stream& st, vgt_event_type e) {
    uint32_t w = eventWrite0(e, false);
    st.packet(CP_EVENT_WRITE, &w, 1);
}

// an event that writes VALUE to ADDRESS when it has completed: how the GPU says the caches are flushed
void eventTimestamp(pm4::Stream& st, vgt_event_type e, uint64_t address, uint32_t value, bool timestampBit) {
    uint32_t w[4] = {eventWrite0(e, timestampBit), uint32_t(address), uint32_t(address >> 32), value};
    st.packet(CP_EVENT_WRITE, w, 4);
}

// the command processor waits until the word at ADDRESS equals VALUE
void waitForWord(pm4::Stream& st, uint64_t address, uint32_t value) {
    uint32_t w[6] = {waitRegMem0(WRITE_EQ, POLL_MEMORY), uint32_t(address), uint32_t(address >> 32), value, ~0u, kDelayLoopCycles};
    st.packet(CP_WAIT_REG_MEM, w, 6);
}

// ... or until it is at least VALUE
void waitForWordAtLeast(pm4::Stream& st, uint64_t address, uint32_t value) {
    uint32_t w[4] = {0, uint32_t(address), uint32_t(address >> 32), value};
    st.packet(CP_WAIT_MEM_GTE, w, 4);
}

uint32_t log2u(uint32_t v) {
    uint32_t r = 0;
    while ((1u << (r + 1)) <= v) r++;
    return r;
}

const char* elementName(uint8_t e) { return e == kElemFloat ? "float" : e == kElemUint ? "uint" : e == kElemInt ? "int" : "?"; }

std::string dimName(const KernelTexture& t) {
    const char* d = t.dim == kTexDim1D ? "1D" : t.dim == kTexDim2D ? "2D" : t.dim == kTexDim3D ? "3D" : t.dim == kTexDimCube ? "a cube" : t.dim == kTexDimMS ? "2D multisample" : t.dim == kTexDimBuf ? "a texture buffer" : "an unknown dimension";
    return std::string(d) + (t.isArray ? " array" : "");
}

}  // namespace

uint32_t maxConcurrentThreads(const Kernel& k) {
    if (k.sharedSize > chip().csSharedMemSize) return 0;
    const uint32_t waveSize = k.doubleThreadsize ? 2u * kThreadsizeBase : kThreadsizeBase;
    uint32_t maxWaves = std::min(kMaxWaves, chip().fibersPerSp / waveSize);
    const uint32_t fullRegs = k.maxReg >= 0 ? uint32_t(k.maxReg + 1) : 0u;
    const uint32_t halfRegs = k.maxHalfReg >= 0 ? uint32_t((k.maxHalfReg + 2) / 2) : 0u;
    const uint32_t regs = k.mergedRegs ? std::max(fullRegs, halfRegs) : (fullRegs + halfRegs);
    if (regs > 0) {
        const uint32_t slotsPerWavePair = regs * (k.doubleThreadsize ? 2u : 1u);
        const uint32_t wavePairs = chip().regSizeVec4 / slotsPerWavePair;
        maxWaves = std::min(maxWaves, wavePairs * chip().waveGranularity);
    }
    if (k.branchstackHw > 0) {
        // ir3_shader_branchstack_hw(v) = ceil(min(branchstack, 64) / 2); compiler->branchstack_size = 64 (32 pairs)
        const uint32_t bsPairs = 32u / k.branchstackHw;
        maxWaves = std::min(maxWaves, bsPairs * chip().waveGranularity);
    }
    return std::min(kMaxLocalThreads, maxWaves * waveSize);
}

uint32_t maxLocalThreads(const Kernel& k) {
    const uint32_t concurrent = maxConcurrentThreads(k);
    if (concurrent == 0 || concurrent >= kMaxLocalThreads) return concurrent;
    uint32_t pow2 = 1;
    while (pow2 * 2 <= concurrent) pow2 *= 2;
    return pow2;
}

bool packFactors(const uint32_t groups[3], const uint32_t local[3], uint32_t sharedBytes, uint32_t f[3]) {
    constexpr uint64_t kMinSaved = 32;   // hardware groups
    f[0] = f[1] = f[2] = 1;
    const uint64_t threads = uint64_t(local[0]) * local[1] * local[2], all = uint64_t(groups[0]) * groups[1] * groups[2];
    if (threads == 0 || threads * 2 > kThreadsizeBase || all < kMinSaved) return false;
    uint32_t room = uint32_t(kThreadsizeBase / threads);
    if (sharedBytes != 0) room = std::min(room, kMaxSharedBytes / packedSharedStride(sharedBytes));
    uint32_t most[3];
    for (int i = 0; i < 3; i++) most[i] = (local[i] & (local[i] - 1)) == 0 ? std::min(room, groups[i]) : 1;
    // Neighbours in the plane read the same weights and neighbouring texels, those along z do neither: a step along z has
    // to save a tenth of the waves. Among equals the squarest.
    auto costOf = [](uint64_t n, uint32_t z) { return n * (9 + z); };
    uint64_t best = all, bestCost = costOf(all, 1);
    uint32_t bestSpread = ~0u;
    for (uint32_t z = 1; z <= most[2]; z++) {
        for (uint32_t y = 1; y <= most[1] && y * z <= room; y++) {
            for (uint32_t x = 1; x <= most[0] && x * y * z <= room; x++) {
                const uint64_t n = uint64_t((groups[0] + x - 1) / x) * ((groups[1] + y - 1) / y) * ((groups[2] + z - 1) / z);
                const uint64_t cost = costOf(n, z);
                const uint32_t spread = std::max(x * local[0], y * local[1]);
                if (cost < bestCost || (cost == bestCost && n < all && spread < bestSpread)) {
                    best = n, bestCost = cost, bestSpread = spread;
                    f[0] = x, f[1] = y, f[2] = z;
                }
            }
        }
    }
    if (all - best >= kMinSaved) return true;
    f[0] = f[1] = f[2] = 1;
    return false;
}

bool encode(pm4::Stream& stream, const Kernel& k, const uint32_t groups[3], const uint32_t local[3],
            const std::vector<Binding>& buffers, const uint32_t* immediates, uint64_t program, uint64_t table,
            uint8_t* tableCpu, std::string* why, const Options& o) {
    Bindings b;
    b.buffers = buffers;
    return encode(stream, k, groups, local, b, immediates, program, table, tableCpu, why, o);
}

namespace {
// the dispatch, direct (GROUPS) or indirect (the counts at INDIRECT, GROUPS then zeros)
bool encodeAny(pm4::Stream& stream, const Kernel& k, const uint32_t groups[3], uint64_t indirect, const uint32_t local[3], const Bindings& bindings,
               const uint32_t* immediates, uint64_t program, uint64_t table, uint8_t* tableCpu, std::string* why, const Options& o) {
    static const char* const axis = "xyz";
    const std::vector<Binding>& buffers = bindings.buffers;
    // --- the grid ---
    uint64_t threads = 1;
    for (int i = 0; i < 3; i++) {
        if (indirect == 0 && groups[i] == 0) {
            return refuse(why, std::string("a grid of 0 work groups along ") + axis[i]);
        }
        if (local[i] == 0 || local[i] > kMaxLocalThreads) {
            return refuse(why, std::string("a threadgroup of ") + n(local[i]) + " along " + axis[i] + ": 1 to " + n(kMaxLocalThreads));
        }
        threads *= local[i];
    }
    if (threads > kMaxLocalThreads) {
        return refuse(why, "a threadgroup of " + n(threads) + " threads: the GPU runs at most " + n(kMaxLocalThreads));
    }
    if (!k.localSizeVariable) {
        for (int i = 0; i < 3; i++) {
            if (local[i] != k.localSize[i]) {
                return refuse(why, std::string(k.name) + " fixes its threadgroup at " + n(k.localSize[0]) + "x" + n(k.localSize[1]) + "x" +
                                       n(k.localSize[2]) + ", not " + n(local[0]) + "x" + n(local[1]) + "x" + n(local[2]));
            }
        }
    }
    // (GPU-46) the hardware's groups: the program's own, or PACK of them in one (compiler.cpp lowerPackedGroups has the ids)
    uint32_t hwLocal[3], hwGroups[3], packWord = 0;
    for (int i = 0; i < 3; i++) {
        const uint32_t f = o.packed ? o.pack[i] : 1;
        if (f == 0 || f > kThreadsizeBase || (f > 1 && (local[i] & (local[i] - 1)) != 0)) {
            return refuse(why, "packing " + n(f) + " threadgroups of " + n(local[i]) + " along " + axis[i]);
        }
        hwLocal[i] = local[i] * f;
        hwGroups[i] = (groups[i] + f - 1) / f;
        packWord |= (f - 1) << (6 * i) | (f > 1 ? log2u(local[i]) : 15u) << (18 + 4 * i);
    }
    // (one wave and no more: the packed kernel's barriers and threadgroup memory rest on it)
    if (o.packed && (indirect != 0 || k.hasBarrier || k.doubleThreadsize || uint64_t(hwLocal[0]) * hwLocal[1] * hwLocal[2] > kThreadsizeBase)) {
        return refuse(why, std::string(k.name) + ": its threadgroups cannot be packed in this dispatch");
    }
    // --- the program ---
    if (k.instrlen == 0 || uint64_t(k.numWords) * 4 < uint64_t(k.instrlen) * 128) {
        return refuse(why, std::string(k.name) + ": " + n(k.numWords) + " words do not hold its instrlen of " + n(k.instrlen) + " units");
    }
    if (k.constlen > 256) {
        return refuse(why, std::string(k.name) + " wants " + n(k.constlen) + " vec4 of constants: compute has 256 on this GPU");
    }
    // private memory: the queue's (CommandBuffer::dispatch binds it), as large as the kernel's fibers want and in the
    // layout it was compiled for -- a smaller one would have one fiber's spills land in the next one's
    const PrivateMemory& pm = bindings.privateMemory;
    if (k.pvtmemSize != 0 && (pm.address == 0 || pm.perFiber < k.pvtmemSize || pm.perWave != (k.pvtmemPerWave && !o.pvtForcePerFiber) || pm.address % 32 != 0)) {
        return refuse(why, std::string(k.name) + " wants " + n(k.pvtmemSize) + " bytes of private memory a fiber" + (k.pvtmemPerWave ? " laid out a wave" : "") +
                               ": the private memory bound has " + n(pm.perFiber) + (pm.perWave ? " laid out a wave" : "") + " at " + n(pm.address));
    }
    uint32_t shared = std::max(k.sharedSize, bindings.sharedBytes);
    const uint32_t sharedStride = packedSharedStride(shared);
    if (o.packed && shared <= kMaxSharedBytes) shared = sharedStride * o.pack[0] * o.pack[1] * o.pack[2];
    if (shared > kMaxSharedBytes) {
        return refuse(why, std::string(k.name) + " with " + n(shared) + " bytes of threadgroup memory: a group has " + n(kMaxSharedBytes) + " on this GPU");
    }
    const uint32_t maxConc = maxConcurrentThreads(k);
    if (maxConc == 0) {
        return refuse(why, std::string(k.name) + " exceeds the SP register file or branchstack capacity for a single wave-pair");
    }
    if (k.hasBarrier && threads > maxConc) {
        return refuse(why, std::string(k.name) + " has a workgroup barrier and a threadgroup of " + n(threads) +
                               " threads: the SP holds at most " + n(maxConc) + " concurrent threads");
    }
    if (k.numSamp > 31) {
        // SP_CS_CONFIG.NSAMP is 5 bits (a6xx.hpp: A6XX_SP_CS_CONFIG_NSAMP__MASK) and field() masks silently: 32 would be written as 0
        return refuse(why, std::string(k.name) + ": numSamp " + n(k.numSamp) + " does not fit SP_CS_CONFIG.NSAMP's 5 bits (31 at most)");
    }
    // an indexed `constant` load ir3 kept as an ldc reads UBO descriptor n, Metal's [[buffer(n)]]: one per UBO ir3 counts,
    // the bound buffer past its offset and its length in vec4 (fd6_emit_ubos, fd6_const.cc:266-296), each bound and
    // starting on a vec4 -- the ldc would otherwise read a descriptor nobody wrote
    uint32_t ubos[kMaxHwUbos * 2];
    uint32_t numUboWords = 0;
    if (k.numUbos > kMaxHwUbos) {
        return refuse(why, std::string(k.name) + " indexes " + n(k.numUbos) + " constant buffers: Adreno's UBO descriptor table holds " + n(kMaxHwUbos));
    }
    for (uint32_t u = 0; u < k.numUbos; u++) {
        if (k.constantDataUbo != 0 && u == k.constantDataUbo - 1) {
            // the constant data (a module's constant table) where the program's words were uploaded (render.cpp's way)
            uint32_t d[2];
            uboDescriptor(program + k.constantDataOffset, (k.constantDataSize + 15) / 16, d);
            ubos[numUboWords++] = d[0];
            ubos[numUboWords++] = d[1];
            continue;
        }
        auto zeroUnboundOn = []() -> bool {
#ifdef __APPLE__
            static const bool on = [] { const char* e = getenv("HM_ZERO_UNBOUND"); return e == nullptr || e[0] == 0 || atoi(e) != 0; }();
            return on;
#else
            const char* e = getenv("HM_ZERO_UNBOUND");
            return e != nullptr && e[0] != 0 && atoi(e) != 0;
#endif
        };
        const uint32_t bufIdx = (k.uboMapped && u < kMaxHwUbos) ? k.uboMap[u] : u;
        if (bufIdx >= buffers.size() || buffers[bufIdx].buffer == nullptr) {
            // the highest is what an ldc reads; one below it may be read by none (render.cpp: uboDescriptors)
            if (u + 1 == k.numUbos && !zeroUnboundOn()) {
                return refuse(why, std::string(k.name) + ": no buffer bound at index " + n(bufIdx) + " (a constant buffer it indexes)");
            }
            ubos[numUboWords++] = 0;
            ubos[numUboWords++] = 0;
            continue;
        }
        const Binding& x = buffers[bufIdx];
        // (a multiple of 4, as a draw's: render.cpp's uboDescriptors and probe 9o2)
        if (x.offset % 4 != 0 || x.offset > x.buffer->length()) {
            return refuse(why, std::string(k.name) + ": buffer " + n(bufIdx) + ": offset " + n(x.offset) + " is not a multiple of 4 inside it");
        }
        uint32_t d[2];
        uboDescriptor(x.buffer->gpuAddress() + x.offset, uint32_t(std::min<uint64_t>((x.buffer->length() - x.offset + 15) / 16, kUboMaxVec4)), d);
        ubos[numUboWords++] = d[0];
        ubos[numUboWords++] = d[1];
    }
    if (k.numTextureSlots > kMaxTextureSlots || (k.samplerMask >> kMaxTextureSlots) != 0) {
        return refuse(why, std::string(k.name) + " names texture or sampler indices past " + n(kMaxTextureSlots - 1) + ": the tables hold " + n(kMaxTextureSlots));
    }
    a6xx_threadsize threadsize = k.doubleThreadsize ? THREAD128 : THREAD64;
    uint32_t subgroup = k.doubleThreadsize ? 2 * kThreadsizeBase : kThreadsizeBase;

    // --- the buffers: one descriptor per IBO slot, sized as the kernel declared or as the buffer is ---
    uint32_t nibo = std::max(k.numBufs, k.numIbos);
    if (nibo > kMaxIbos) {
        return refuse(why, n(nibo) + " buffer slots: the descriptor table holds " + n(kMaxIbos));
    }
    // bytes: what the program bound (its length past the offset); mapped: what the GPU can read there without a
    // fault (the object's pages past the offset; the object is whole pages, so it is never less)
    auto bound = [&](uint32_t slot, uint64_t* address, uint64_t* bytes, uint64_t* mapped = nullptr) -> bool {
        if (slot >= buffers.size() || buffers[slot].buffer == nullptr) {
            return refuse(why, std::string(k.name) + ": no buffer bound at index " + n(slot));
        }
        const Binding& b = buffers[slot];
        if (b.offset % 4 != 0 || b.offset > b.buffer->length()) {
            return refuse(why, "buffer " + n(slot) + ": offset " + n(b.offset) + " is not a multiple of 4 inside it");
        }
        *address = b.buffer->gpuAddress() + b.offset;
        *bytes = b.buffer->length() - b.offset;
        if (mapped != nullptr) *mapped = b.buffer->bo().size() - b.offset;
        return true;
    };
    // the texture at Metal index I as the kernel's instructions address it: the kernel's shape (textures[I]) against the
    // texture's; a sampled texture is read through the texture table, an image stored (and loaded) through an IBO slot
    auto boundTexture = [&](uint32_t i, const Texture** out) -> bool {
        const KernelTexture& t = k.textures[i];
        if (t.levelOf != 0) i = t.levelOf - 1u;   // (GPU-43) one of that texture's mip levels
        if (i >= bindings.textures.size() || bindings.textures[i] == nullptr) {
            return refuse(why, std::string(k.name) + ": no texture bound at index " + n(i));
        }
        const Texture* tex = bindings.textures[i];
        // an image is stored through storageDescriptor, which knows the 2D, 2D-array and 3D layouts (and a cube's
        // faces, but Metal has no writable cube in a kernel's signature that reaches here as one); a sampled texture is
        // read through the same descriptor a draw uses, so every type a draw takes
        const bool storable = tex->type() == TextureType::k2D || tex->type() == TextureType::k2DArray || tex->type() == TextureType::k3D ||
                              tex->type() == TextureType::kTextureBuffer;
        if (!tex->isShaped(t) || (t.kind == kTexImage && !storable)) {
            return refuse(why, std::string(k.name) + " addresses texture " + n(i) + " as " + dimName(t) + (t.kind == kTexImage ? " image" : "") +
                                   "; texture " + n(i) + " is of type " + n(uint32_t(tex->type())) +
                                   ": a kernel stores into 2D, 2D-array and 3D textures and samples every type, each as itself");
        }
        if (t.element != tex->info().element) {
            return refuse(why, "texture " + n(i) + " is " + tex->info().name + " (" + elementName(tex->info().element) + "); " + k.name +
                                   (t.kind == kTexImage ? " stores through it as texture2d<" : " reads it as texture2d<") + elementName(t.element) + ">");
        }
        if (t.kind == kTexImage) {
            if (t.write && (tex->usage() & kTextureUsageWrite) == 0) {
                return refuse(why, "texture " + n(i) + " was made without shader-write usage; " + k.name + " writes it");
            }
            // (upstream 22e6af71) a read through a texture made without shader-read usage is served, as by Apple's
            // driver: render.cpp, where a draw samples one
        }
        *out = tex;
        return true;
    };
    // (GPU-51 Perf #5) Validate all IBO/texture/sampler/constant/UBO bindings into stack arrays FIRST, then allocate
    // a compact GPU descriptor piece (via o.taker when supplied) so we avoid allocating 8192 B and zeroing 2560 B per dispatch.
    TexConst iboDescs[kMaxIbos];
    uint64_t iboHoleMask = 0;
    for (uint32_t slot = 0; slot < nibo; slot++) {
        TexConst d{};
        if (k.numBufs != 0 || slot < k.numSsbos) {
            // a text kernel's @buf, or a device buffer (an SSBO) of an AIR kernel: Metal's [[buffer(slot)]]
#ifdef __APPLE__
            static const bool zeroUnbound = [] { const char* e = getenv("HM_ZERO_UNBOUND"); return e == nullptr || e[0] == 0 || atoi(e) != 0; }();
#else
            const char* zuEnv = getenv("HM_ZERO_UNBOUND");
            const bool zeroUnbound = zuEnv != nullptr && zuEnv[0] != 0 && atoi(zuEnv) != 0;
#endif
            if (k.numBufs == 0 && zeroUnbound && (slot >= buffers.size() || buffers[slot].buffer == nullptr)) {
                // (redfin GPU-14) optional unbound AIR compute buffer (e.g. CoreML bias/aux buffer): bind the
                // table's zeroed scratch hole (real mapped memory, never faulting on speculative/guarded reads)
                iboHoleMask |= (1ull << slot);
            } else {
                uint64_t address = 0, bytes = 0;
                if (!bound(slot, &address, &bytes)) {
                    return false;
                }
                if (slot < k.numBufs) {
                    if (bytes < k.bufs[slot].sizeBytes) {
                        return refuse(why, std::string(k.name) + " declares buffer " + n(slot) + " as " + n(k.bufs[slot].sizeBytes) + " bytes; " +
                                               n(bytes) + " are bound");
                    }
                    bytes = k.bufs[slot].sizeBytes;   // the descriptor covers what the kernel declared, not what lies beyond
                }
                if (bytes / 4 >= (1ull << 30)) {
                    return refuse(why, "buffer " + n(slot) + " is longer than a descriptor counts");
                }
                d = bufferIbo(address, uint32_t(bytes / 4));
            }
        } else {
            uint32_t i = slot - k.numSsbos;
            if (i < kMaxTextureSlots && k.textures[i].kind == kTexImage) {
                const Texture* tex = nullptr;
                if (!boundTexture(i, &tex)) {
                    return false;
                }
                const KernelTexture& t = k.textures[i];
                if (t.levelOf == 0) {
                    d = tex->storageDescriptor();
                } else if (t.level < tex->levels()) {
                    d = tex->storageDescriptor(t.level);
                } else {
                    iboHoleMask |= (1ull << slot);
                }
            } else {
                iboHoleMask |= (1ull << slot);
            }
        }
        iboDescs[slot] = d;
    }

    // --- the textures and samplers: validated into stack buffers ---
    uint32_t numTex = k.numTextureSlots, numSampDesc = 0;
    TexConst texDescs[kMaxTextureSlots];
    uint32_t texValidMask = 0;
    uint32_t sampDescs[kMaxTextureSlots][4];
    uint32_t sampValidMask = 0;
    if (numTex != 0) {
        for (uint32_t t = 0; t < numTex; t++) {
            if (k.textures[t].kind != kTexSampled) continue;
            const Texture* tex = nullptr;
            if (!boundTexture(t, &tex)) {
                return false;
            }
            texDescs[t] = tex->sampledDescriptor();
            texValidMask |= (1u << t);
        }
        numSampDesc = 1;
        for (uint32_t m = 0; m < kMaxTextureSlots; m++) {
            if ((k.samplerMask >> m) & 1) numSampDesc = m + 1;
        }
        for (uint32_t m = 0; m < numSampDesc; m++) {
            if (((k.samplerMask >> m) & 1) == 0) continue;
            if (m >= bindings.samplers.size() || bindings.samplers[m] == nullptr) {
                return refuse(why, std::string(k.name) + ": no sampler bound at index " + n(m));
            }
            memcpy(sampDescs[m], bindings.samplers[m]->words, 16);
            sampValidMask |= (1u << m);
        }
    }

    // --- the constants (stack fast-path: constlen <= 256 -> at most 1024 dwords) ---
    const uint32_t immPadded = (k.numImmediates + 3u) & ~3u;
    if (immPadded / 4 > k.constlen) {
        return refuse(why, std::string(k.name) + ": " + n(immPadded / 4) + " vec4 of constants at " + n(k.immediatesOffsetVec4) + " run past its constlen of " + n(k.constlen));
    }
    uint32_t immBuf[256 * 4];
    const uint32_t* immSrc = immediates != nullptr ? immediates : k.immediates;
    if (k.numImmediates != 0 && immSrc != nullptr) {
        memcpy(immBuf, immSrc, 4ull * k.numImmediates);
    }
    for (uint32_t z = k.numImmediates; z < immPadded; z++) immBuf[z] = 0;
    for (uint32_t i = 0; i < k.numBufs; i++) {
        if (k.bufs[i].constRegid != kNoConstRegid) {
            uint64_t address = 0, bytes = 0;
            bound(i, &address, &bytes);
            int64_t at = int64_t(k.bufs[i].constRegid) - int64_t(k.immediatesOffsetVec4) * 4;
            if (at < 0 || uint64_t(at) + 1 >= immPadded) {
                return refuse(why, std::string(k.name) + ": buffer " + n(i) + "'s address slot c" + n(k.bufs[i].constRegid / 4) + " is outside its constants");
            }
            immBuf[size_t(at)] = uint32_t(address);
            immBuf[size_t(at) + 1] = uint32_t(address >> 32);
        }
    }
    if (k.numwgConstRegid != kNoConstRegid) {
        int64_t at = int64_t(k.numwgConstRegid) - int64_t(k.immediatesOffsetVec4) * 4;
        if (at < 0 || uint64_t(at) + 2 >= immPadded) {
            return refuse(why, std::string(k.name) + ": the work group count's slot is outside its constants");
        }
        for (int i = 0; i < 3; i++) immBuf[size_t(at) + i] = groups[i];
        if (indirect != 0 && k.numwgConstRegid % 4 != 0) {
            return refuse(why, std::string(k.name) + ": its work group count is at c" + n(k.numwgConstRegid / 4) + "." + "xyzw"[k.numwgConstRegid % 4] +
                                   ", not a vec4's start: an indirect dispatch loads the counts a vec4 at a time");
        }
    }
    uint32_t immUnits = immPadded / 4;
    if (immUnits != 0 && k.immediatesOffsetVec4 + immUnits > k.constlen) {
        return refuse(why, std::string(k.name) + ": " + n(immUnits) + " vec4 of constants at " + n(k.immediatesOffsetVec4) + " run past its constlen of " + n(k.constlen));
    }
    // struct ir3_driver_params_cs (Mesa ir3_shader.h), as Gallium's ir3_build_driver_params_cs fills it
    uint32_t params[16] = {groups[0], groups[1], groups[2], 3, o.gridThreads[0], o.gridThreads[1], o.gridThreads[2], subgroup, local[0], local[1], local[2], log2u(subgroup), 0, 0, 0, 0};
    if (o.packed) {
        params[3] = sharedStride;
        params[11] = packWord;
        if (o.gridThreads[0] == 0) {
            for (int i = 0; i < 3; i++) params[4 + i] = groups[i] * local[i];
        }
    }
    if (k.driverParamsOffsetVec4 >= 0 && uint32_t(k.driverParamsOffsetVec4) + 4 > k.constlen) {
        return refuse(why, std::string(k.name) + ": its driver params at vec4 " + n(uint32_t(k.driverParamsOffsetVec4)) + " run past its constlen of " + n(k.constlen));
    }
    // (a source off 16 bytes is loaded direct from a snapshot of the words: render.cpp's PushedRange says why)
    struct Range { uint32_t offsetVec4 = 0, units = 0; uint64_t from = 0; std::vector<uint32_t> words; };
    Range ranges[kMaxUboRanges];
    uint32_t numRanges = 0;
    for (uint32_t i = 0; i < k.numUboRanges; i++) {
        const KernelUboRange& r = k.uboRanges[i];
        if (k.constantDataUbo != 0 && r.block == k.constantDataUbo - 1) {
            if (r.offsetVec4 + r.sizeDwords / 4 > k.constlen) {
                return refuse(why, std::string(k.name) + ": its constant data's range runs past its constlen");
            }
            Range g{r.offsetVec4, r.sizeDwords / 4, 0, std::vector<uint32_t>(r.sizeDwords, 0u)};
            for (uint32_t d = 0; d < r.sizeDwords; d++) {
                if (uint64_t(r.startDword + d) * 4 + 4 <= k.constantDataSize) g.words[d] = k.words[k.constantDataOffset / 4 + r.startDword + d];
            }
            ranges[numRanges++] = std::move(g);
            continue;
        }
        const uint32_t bufIdx = (k.uboMapped && r.block < kMaxHwUbos) ? k.uboMap[r.block] : r.block;
#ifdef __APPLE__
        static const bool zeroUnbound = [] { const char* e = getenv("HM_ZERO_UNBOUND"); return e == nullptr || e[0] == 0 || atoi(e) != 0; }();
#else
        const char* zuEnv = getenv("HM_ZERO_UNBOUND");
        const bool zeroUnbound = zuEnv != nullptr && zuEnv[0] != 0 && atoi(zuEnv) != 0;
#endif
        if (zeroUnbound && (bufIdx >= buffers.size() || buffers[bufIdx].buffer == nullptr) &&
            r.sizeDwords != 0 && r.sizeDwords % 4 == 0 && r.offsetVec4 + r.sizeDwords / 4 <= k.constlen) {
            ranges[numRanges++] = Range{r.offsetVec4, r.sizeDwords / 4, 0, std::vector<uint32_t>(r.sizeDwords, 0u)};
            continue;
        }
        uint64_t address = 0, bytes = 0, mapped = 0;
        if (!bound(bufIdx, &address, &bytes, &mapped)) {
            return false;
        }
        if (r.sizeDwords == 0 || r.sizeDwords % 4 != 0) {
            return refuse(why, std::string(k.name) + ": a constant range of " + n(r.sizeDwords) + " dwords, not a whole number of vec4");
        }
        if (uint64_t(r.startDword) * 4 + uint64_t(r.sizeDwords) * 4 > mapped) {
            return refuse(why, std::string(k.name) + " reads " + n(r.sizeDwords * 4) + " bytes at " + n(r.startDword * 4) + " of constant buffer " + n(bufIdx) +
                                   "; " + n(bytes) + " are bound and " + n(mapped) + " mapped behind the offset");
        }
        if (r.offsetVec4 + r.sizeDwords / 4 > k.constlen) {
            return refuse(why, std::string(k.name) + ": constant buffer " + n(bufIdx) + "'s range at vec4 " + n(r.offsetVec4) + " runs past its constlen");
        }
        Range g{r.offsetVec4, r.sizeDwords / 4, address + 4ull * r.startDword, {}};
        if (g.from % 16 != 0) {
            const Binding& x = buffers[bufIdx];
            if (x.buffer->contents() == nullptr) {
                return refuse(why, std::string(k.name) + ": constant buffer " + n(bufIdx) + " is bound at an address the CP cannot load from (not a multiple of 16) and is mapped nowhere to copy from");
            }
            g.words.resize(r.sizeDwords);
            memcpy(g.words.data(), static_cast<const uint8_t*>(x.buffer->contents()) + x.offset + 4ull * r.startDword, 4ull * r.sizeDwords);
        }
        ranges[numRanges++] = std::move(g);
    }

    // --- nothing is refused from here on: allocate/populate compact table (or fixed kTable* layout) ---
    uint32_t iboOff = kTableIbosAt;
    uint32_t texConstOff = kTableTexConstAt;
    uint32_t texSampOff = kTableTexSampAt;
    uint32_t holeOff = kTableHoleAt;
    uint32_t borderOff = kTableBorderColorAt;
    uint32_t tsOff = kTableTimestampsAt;
    uint32_t indOff = kTableIndirectAt;
    if (o.taker != nullptr) {
        uint32_t cur = 0;
        auto takePart = [&](uint32_t sz, uint32_t align) -> uint32_t {
            cur = (cur + align - 1u) & ~(align - 1u);
            const uint32_t at = cur;
            cur += sz;
            return at;
        };
        if (o.tpState) borderOff = takePart(3u * 128u, 128u);
        if (nibo != 0) iboOff = takePart(64u * nibo, 64u);
        if (numTex != 0 && o.texState) {
            texConstOff = takePart(64u * numTex, 64u);
            texSampOff = takePart(16u * numSampDesc, 16u);
        }
        if (iboHoleMask != 0) holeOff = takePart(64u, 64u);
        if (o.tail) tsOff = takePart(64u, 16u);
        if (indirect != 0) indOff = takePart(32u, 16u);
        if (cur != 0) {
            if (!o.taker->take(o.taker->ctx, cur, &table, &tableCpu, why)) {
                return false;
            }
        }
    }
    if (iboHoleMask != 0) {
        memset(tableCpu + holeOff, 0, 64);
        const TexConst holeDesc = bufferIbo(table + holeOff, 1);
        for (uint32_t slot = 0; slot < nibo; slot++) {
            if ((iboHoleMask >> slot) & 1ull) iboDescs[slot] = holeDesc;
        }
    }
    if (nibo != 0) {
        for (uint32_t slot = 0; slot < nibo; slot++) {
            memcpy(tableCpu + iboOff + 64u * slot, iboDescs[slot].dword, sizeof(iboDescs[slot].dword));
        }
    }
    if (o.tpState) writeBorderColors(tableCpu + borderOff);
    if (o.tail) memset(tableCpu + tsOff, 0, 64);
    if (numTex != 0 && o.texState) {
        for (uint32_t t = 0; t < numTex; t++) {
            if ((texValidMask >> t) & 1u) {
                memcpy(tableCpu + texConstOff + 64u * t, texDescs[t].dword, sizeof(texDescs[t].dword));
            } else {
                memset(tableCpu + texConstOff + 64u * t, 0, 64);
            }
        }
        for (uint32_t m = 0; m < numSampDesc; m++) {
            if ((sampValidMask >> m) & 1u) {
                memcpy(tableCpu + texSampOff + 16u * m, sampDescs[m], 16);
            } else {
                memset(tableCpu + texSampOff + 16u * m, 0, 16);
            }
        }
    }
    if (o.invalidateFirst && chip().invalidateBeforeState) {
        // (redfin) the A620: what the CPU, a blit or an earlier dispatch wrote is what the loads below read
        // (tu_emit_cache_flush / fd6_barrier_flush run before a dispatch's state, not after it)
        event(stream, CACHE_INVALIDATE);
        stream.waitForIdle();
    }
    if (o.prelude) {
        reg(stream, REG_A6XX_SP_MODE_CONTROL, A6XX_SP_MODE_CONTROL_CONSTANT_DEMOTION_ENABLE | A6XX_SP_MODE_CONTROL_ISAMMODE(ISAMMODE_GL));
        reg(stream, REG_A6XX_SP_PERFCTR_ENABLE, A6XX_SP_PERFCTR_ENABLE_CS);
        reg(stream, REG_A6XX_SP_FLOAT_CNTL, 0);
    }
    if (o.tpState) {
        // the TP's own copy of ISAMMODE (isaml's coordinate convention depends on it, and SP_MODE_CONTROL's copy above is
        // not it: Gallium writes both, fd6_emit.cc:977-981), and the border colour table both TP base registers read for
        // a CLAMP_TO_BORDER sampler (fd6_emit.cc:1035-1038): entry 0 of it, zeros, is in the dispatch's own table
        reg(stream, REG_A6XX_SP_TP_MODE_CNTL, spTpModeCntl());
        reg64(stream, REG_A6XX_SP_TP_BORDER_COLOR_BASE_ADDR, table + borderOff);
        reg64(stream, REG_A6XX_SP_PS_TP_BORDER_COLOR_BASE_ADDR, table + borderOff);
    }
    if (o.skipProgram) {
        if (o.invalidateCmd && nibo != 0) {
            reg(stream, REG_A6XX_HLSQ_INVALIDATE_CMD, A6XX_HLSQ_INVALIDATE_CMD_CS_IBO);
        }
    } else {
        if (o.invalidateCmd) {
            // whatever state loads are still queued for any stage are dropped before the new program's
            reg(stream, REG_A6XX_HLSQ_INVALIDATE_CMD,
                A6XX_HLSQ_INVALIDATE_CMD_VS_STATE | A6XX_HLSQ_INVALIDATE_CMD_HS_STATE | A6XX_HLSQ_INVALIDATE_CMD_DS_STATE |
                    A6XX_HLSQ_INVALIDATE_CMD_GS_STATE | A6XX_HLSQ_INVALIDATE_CMD_FS_STATE | A6XX_HLSQ_INVALIDATE_CMD_CS_STATE |
                    A6XX_HLSQ_INVALIDATE_CMD_CS_IBO | A6XX_HLSQ_INVALIDATE_CMD_GFX_IBO);
        }
        reg(stream, REG_A6XX_HLSQ_CS_CNTL, hlsqCsCntl(k.constlen));
        {
            uint32_t v[2] = {spCsConfig(nibo, k.numSamp, k.numSamp), k.instrlen};   // SP_CS_CONFIG, SP_CS_INSTRLEN
            stream.registers(REG_A6XX_SP_CS_CONFIG, v, 2);
        }
        reg(stream, REG_A6XX_SP_CS_CTRL_REG0,
            spCsCtrlReg0(uint32_t(k.maxReg + 1), uint32_t(k.maxHalfReg + 1), k.branchstackHw, threadsize, k.mergedRegs, k.earlyPreamble && chip().hasEarlyPreamble));
        // the shared memory and constant split, in both the SP's and (gen4's) the HLSQ's copy, the same value: Gallium gives
        // the HLSQ the real size where computerator writes 1, and the one that is right when they disagree is not measured
        uint32_t ctrl1 = spCsCtrlReg1(shared, k.constlen);
        reg(stream, REG_A6XX_SP_CS_CTRL_REG1, ctrl1);
        // (redfin) the copies exist on gen4 alone (has_lpac): an A620 has no such registers
        const bool lpac = chip().hasLpac;
        if (o.hlsqCopies && lpac) {
            reg(stream, REG_A6XX_HLSQ_CS_CTRL_REG1, ctrl1);
        }
        {
            uint32_t v[2] = {csCntl0(k.workGroupIdRegid, k.localIdRegid), csCntl1(threadsize)};
            stream.registers(REG_A6XX_HLSQ_CS_CNTL_0, v, 2);   // HLSQ_CS_CNTL_0, HLSQ_CS_CNTL_1
            if (o.hlsqCopies && lpac) {
                stream.registers(REG_A6XX_SP_CS_CNTL_0, v, 2); // SP_CS_CNTL_0, SP_CS_CNTL_1 (has_lpac)
            }
        }
        {
            uint32_t v[3] = {0, uint32_t(program), uint32_t(program >> 32)};   // SP_CS_OBJ_FIRST_EXEC_OFFSET, SP_CS_OBJ_START lo, hi
            stream.registers(REG_A6XX_SP_CS_OBJ_FIRST_EXEC_OFFSET, v, 3);
        }
        if (k.pvtmemSize != 0) {
            // SP_CS_PVT_MEM_PARAM, _ADDR lo, hi, _SIZE and the stack offset as tu6_emit_xs writes a stage's (the draw's the same)
            uint32_t v[4] = {A6XX_SP_CS_PVT_MEM_PARAM_MEMSIZEPERITEM(pm.perFiber), uint32_t(pm.address), uint32_t(pm.address >> 32),
                             A6XX_SP_CS_PVT_MEM_SIZE_TOTALPVTMEMSIZE(pm.perSp) | (pm.perWave ? A6XX_SP_CS_PVT_MEM_SIZE_PERWAVEMEMLAYOUT : 0u)};
            stream.registers(REG_A6XX_SP_CS_PVT_MEM_PARAM, v, 4);
            reg(stream, REG_A6XX_SP_CS_PVT_MEM_HW_STACK_OFFSET, A6XX_SP_CS_PVT_MEM_HW_STACK_OFFSET_OFFSET(pm.perSp));
        } else if (o.pvtmemZero) {
            uint32_t v[4] = {0, 0, 0, 0};   // SP_CS_PVT_MEM_PARAM, _ADDR lo, hi, _SIZE: no private memory
            stream.registers(REG_A6XX_SP_CS_PVT_MEM_PARAM, v, 4);
            reg(stream, REG_A6XX_SP_CS_PVT_MEM_HW_STACK_OFFSET, 0);
        }
        loadIndirect(stream, ST6_SHADER, 0, std::min({k.instrlen, chip().instrCacheSize, o.preloadCap != 0 ? o.preloadCap : chip().instrCacheSize}), program);
    }
    if (immUnits != 0) {
        loadDirect(stream, ST6_CONSTANTS, k.immediatesOffsetVec4, immUnits, immBuf, immPadded);
    }
    if (k.driverParamsOffsetVec4 >= 0) {
        loadDirect(stream, ST6_CONSTANTS, uint32_t(k.driverParamsOffsetVec4), 4, params, 16);
    }
    for (uint32_t ri = 0; ri < numRanges; ri++) {
        const Range& r = ranges[ri];
        if (!r.words.empty()) {
            loadDirect(stream, ST6_CONSTANTS, r.offsetVec4, r.units, r.words.data(), uint32_t(r.words.size()));
        } else {
            loadIndirect(stream, ST6_CONSTANTS, r.offsetVec4, r.units, r.from);
        }
    }
    if (numUboWords != 0) {
        loadDirect(stream, ST6_UBO, 0, numUboWords / 2, ubos, numUboWords);
    }
    if (nibo != 0) {
        loadIndirect(stream, ST6_IBO, 0, nibo, table + iboOff);
        reg64(stream, REG_A6XX_SP_CS_IBO, table + iboOff);
        reg(stream, REG_A6XX_SP_CS_IBO_COUNT, nibo);
    }
    if (numTex != 0 && o.texState) {
        loadIndirect(stream, ST6_SHADER, 0, numSampDesc, table + texSampOff, SB6_CS_TEX);
        reg64(stream, REG_A6XX_SP_CS_TEX_SAMP, table + texSampOff);
        loadIndirect(stream, ST6_CONSTANTS, 0, numTex, table + texConstOff, SB6_CS_TEX);
        reg64(stream, REG_A6XX_SP_CS_TEX_CONST, table + texConstOff);
        reg(stream, REG_A6XX_SP_CS_TEX_COUNT, numTex);
    }
    if (indirect != 0) {
        uint32_t* lanes = reinterpret_cast<uint32_t*>(tableCpu + indOff);
        lanes[3] = 0;
        if (k.numwgConstRegid != kNoConstRegid) {
            const size_t at = size_t(k.numwgConstRegid - k.immediatesOffsetVec4 * 4) + 3;
            lanes[3] = at < immPadded ? immBuf[at] : 0;
        }
        lanes[7] = params[3];
        stream.waitForIdle();
        for (uint32_t v = 0; v < 2; v++) {
            for (uint32_t i = 0; i < 3; i++) {
                const uint64_t dst = table + indOff + 16 * v + 4 * i, src = indirect + 4 * i;
                uint32_t w[5] = {0, uint32_t(dst), uint32_t(dst >> 32), uint32_t(src), uint32_t(src >> 32)};
                stream.packet(CP_MEM_TO_MEM, w, 5);
            }
        }
        stream.packet(pm4::kWaitMemWrites, nullptr, 0);
        event(stream, CACHE_INVALIDATE);
        stream.waitForIdle();
        if (k.numwgConstRegid != kNoConstRegid) loadIndirect(stream, ST6_CONSTANTS, k.numwgConstRegid / 4, 1, table + indOff);
        if (k.driverParamsOffsetVec4 >= 0) loadIndirect(stream, ST6_CONSTANTS, uint32_t(k.driverParamsOffsetVec4), 1, table + indOff + 16);
    }
    if (o.invalidate) {
        // what the CPU or a blit wrote last is what the kernel reads
        event(stream, CACHE_INVALIDATE);
    }
    if (o.marker) {
        uint32_t w = setMarker0(RM6_COMPUTE);
        stream.packet(CP_SET_MARKER, &w, 1);
    }
    {
        uint32_t v[7] = {ndrange0(3, hwLocal[0], hwLocal[1], hwLocal[2]), hwLocal[0] * hwGroups[0], 0, hwLocal[1] * hwGroups[1], 0, hwLocal[2] * hwGroups[2], 0};
        stream.registers(REG_A6XX_HLSQ_CS_NDRANGE_0, v, 7);
        uint32_t ones[3] = {1, 1, 1};
        stream.registers(REG_A6XX_HLSQ_CS_KERNEL_GROUP_X, ones, 3);
    }
    // A program longer than the instruction cache is fetched from memory as it runs, and that fetch is bounds-checked
    // against SP_FS_INSTRLEN of the other register context instead of SP_CS_INSTRLEN (Mesa issue 5892, MR 19023: "affects
    // all known gens"; Gallium's fd6_compute.cc and turnip's tu_dispatch work around it the same way). Measured here:
    // with SP_FS_INSTRLEN left as it was, a 134-unit chain finished with every word wrong and a 492-unit one hung. So the
    // FS length is set to the kernel's and a LABEL event rolls the context before the dispatch, and another after it, so
    // that the write and CP_EXEC_CS cannot race.
    const bool instrlenWorkaround = k.instrlen > chip().instrCacheSize || (o.preloadCap != 0 && k.instrlen > o.preloadCap);
    if (instrlenWorkaround) {
        reg(stream, REG_A6XX_SP_FS_INSTRLEN, k.instrlen);
        event(stream, LABEL);
    }
    if (indirect != 0) {
        uint32_t w[4] = {0, uint32_t(indirect), uint32_t(indirect >> 32), execCsIndirect3(local[0], local[1], local[2])};
        stream.packet(CP_EXEC_CS_INDIRECT, w, 4);
    } else {
        uint32_t w[4] = {0, hwGroups[0], hwGroups[1], hwGroups[2]};
        stream.packet(CP_EXEC_CS, w, 4);
    }
    if (instrlenWorkaround) {
        event(stream, LABEL);
    }
    if (o.waitAfter || instrlenWorkaround || indirect != 0 || o.tail) {
        stream.waitForIdle();
    }
    if (o.tail) {
        // the end, as computerator's cache_flush: the GPU says it is done, the caches are flushed, and the flush is waited for
        uint64_t ts = table + tsOff;
        if (o.tailRbDone) {
            eventTimestamp(stream, RB_DONE_TS, ts, 1, o.tailTimestampBit);
            waitForWord(stream, ts, 1);
        }
        if (o.tailCacheFlush) {
            eventTimestamp(stream, CACHE_FLUSH_TS, ts + 4, 2, o.tailTimestampBit);
            waitForWordAtLeast(stream, ts + 4, 2);
        }
    }
    return true;
}
}  // namespace

bool encode(pm4::Stream& stream, const Kernel& k, const uint32_t groups[3], const uint32_t local[3], const Bindings& bindings,
            const uint32_t* immediates, uint64_t program, uint64_t table, uint8_t* tableCpu, std::string* why, const Options& o) {
    return encodeAny(stream, k, groups, 0, local, bindings, immediates, program, table, tableCpu, why, o);
}

bool encodeIndirect(pm4::Stream& stream, const Kernel& k, uint64_t indirect, const uint32_t local[3], const Bindings& bindings,
                    const uint32_t* immediates, uint64_t program, uint64_t table, uint8_t* tableCpu, std::string* why, const Options& o) {
    if (indirect == 0 || indirect % 4 != 0) {
        return refuse(why, "an indirect dispatch's counts at " + n(indirect) + ": a buffer's address, a multiple of 4");
    }
    const uint32_t none[3] = {0, 0, 0};
    return encodeAny(stream, k, none, indirect, local, bindings, immediates, program, table, tableCpu, why, o);
}

}  // namespace compute

bool CommandBuffer::dispatch(const Kernel& k, const uint32_t groups[3], const uint32_t* local, const std::vector<Binding>& buffers,
                             const uint32_t* immediates, const compute::Options& options) {
    Bindings b;
    b.buffers = buffers;
    return dispatch(k, groups, local, b, immediates, options);
}

// (GPU-43) BINDINGS with the textures where a kernel with a slot map addresses them (kernel.hpp: texMap)
static Bindings slotted(const Kernel& k, const Bindings& bindings) {
    Bindings b = bindings;
    b.textures.assign(kMaxTextureSlots, nullptr);
    for (uint32_t i = 0; i < kMaxTextureSlots; i++) {
        if (k.texMap[i] < bindings.textures.size()) b.textures[i] = bindings.textures[k.texMap[i]];
    }
    return b;
}

bool CommandBuffer::dispatch(const Kernel& k, const uint32_t groups[3], const uint32_t* local, const Bindings& bindings,
                             const uint32_t* immediates, const compute::Options& options) {
    if (k.texMapped) return dispatchAny(k, groups, nullptr, 0, local, slotted(k, bindings), immediates, options);
    return dispatchAny(k, groups, nullptr, 0, local, bindings, immediates, options);
}

bool CommandBuffer::dispatchIndirect(const Kernel& k, const Buffer& args, uint64_t offset, const uint32_t* local, const Bindings& bindings,
                                     const uint32_t* immediates, const compute::Options& options) {
    if (offset % 4 != 0 || offset > args.length() || 12 > args.length() - offset) {
        return fail("an indirect dispatch's counts at " + std::to_string(offset) + " of a " + std::to_string(args.length()) +
                    "-byte buffer: three words inside it, at a multiple of 4");
    }
    if (k.texMapped) return dispatchAny(k, nullptr, &args, offset, local, slotted(k, bindings), immediates, options);
    return dispatchAny(k, nullptr, &args, offset, local, bindings, immediates, options);
}

bool CommandBuffer::dispatchAny(const Kernel& k, const uint32_t* groups, const Buffer* args, uint64_t offset, const uint32_t* local,
                                const Bindings& bindings, const uint32_t* immediates, const compute::Options& options) {
    const framecap::CallTimer capTimer;
    const bool capActive = capEnsureAttached();
    if (status_ > kEnqueued) {
        return fail("dispatch after commit");
    }
    if (!freshen(bindings)) return false;
    if (hangDumpOn()) {   // (redfin hmv6) HM_HANG_DUMP: the groups (0 0 0: indirect) and the local size
        mark(Mark{uint32_t(stream_.words().size()), kMarkDispatch, 0, groups != nullptr ? groups[0] : 0, groups != nullptr ? groups[1] : 0,
                  groups != nullptr ? groups[2] : 0, (local != nullptr ? local[0] : k.localSize[0]) * (local != nullptr ? local[1] * local[2] : k.localSize[1] * k.localSize[2]),
                  k.numWords, k.pvtmemSize | (k.pvtmemPerWave ? 0x80000000u : 0u), &k, k.name});
    }
    std::string why;
    const uint64_t program = programAddress(k, &why);
    if (program == 0) {
        return fail(std::string("no memory for the program: ") + why);
    }
    uint32_t loc[3] = {k.localSize[0], k.localSize[1], k.localSize[2]};
    if (local != nullptr) {
        for (int i = 0; i < 3; i++) loc[i] = local[i];
    }
    // private memory is the queue's, as for a draw: the kernel spills into it, so the submission names it for writing
    Bindings withScratch;
    const Bindings* b = &bindings;
    std::shared_ptr<Buffer> scratch;
    if (k.pvtmemSize != 0) {
        withScratch = bindings;
        const bool perWave = k.pvtmemPerWave && !options.pvtForcePerFiber;
        scratch = options.pvtFiberScale > 1 || options.pvtBufferScale > 1
                      ? queue_.privateMemoryScaled(k.pvtmemSize, perWave, options.pvtFiberScale, options.pvtBufferScale, &withScratch.privateMemory, &why)
                      : queue_.privateMemory(k.pvtmemSize, perWave, &withScratch.privateMemory, &why);
        if (scratch == nullptr) {
            return fail(std::string("no private memory: ") + why);
        }
        b = &withScratch;
    }
    // (GPU-26) Redirect extended-range textures (e.g. HDRProcessing hdr10_packed420_cif10 writing 'w30r' BGR10_XR_sRGB)
    // through their RGBA16Float companions/copies so stib/sam preserve extended-range + sRGB encoding.
    Bindings xrBindings;
    const Bindings* xrUse = b;
    if (!xrRedirectCompute(k, *b, &xrBindings, &xrUse, &why)) {
        return refuseWork("an extended-range texture in compute: " + why);
    }
    if (xrUse != b) {
        withScratch = *xrUse;
        b = &withScratch;
    }
    // (DSP-13) HM_YCBCR=native in compute dispatches (e.g. HDRProcessing hdr10_packed420_cif10 sampling format 543):
    // substitute the GPU-decoded copy (queued in ycLate_ for ycbcrDecodeDeferred) just like CommandBuffer::draw().
    for (size_t i = 0; i < b->textures.size(); i++) {
        const Texture* t = b->textures[i];
        if (t == nullptr || !t->ycbcrDecoded()) continue;
        const Texture* decoded = nullptr;
        for (const auto& [src, copy] : ycDecoded_) {
            if (src == t) decoded = copy.get();
        }
        if (decoded == nullptr) {
            bool decode = false;
            uint64_t gen = 0;
            std::shared_ptr<Texture> c = t->ycbcrCopyFor(queue_.gpu(), &decode, &gen, &why);
            if (c == nullptr) return refuseWork("a two-plane YCbCr texture's decoded copy in compute: " + why);
            keepAlive(c);
            if (decode) {
                YcLate l;
                l.source = Texture::byResourceId(t->resourceId());
                l.copy = c;
                l.gen = gen;
                ycLate_.push_back(std::move(l));
            } else {
                ycbcrCountReuse();
            }
            ycDecoded_.emplace_back(t, c);
            decoded = c.get();
        }
        if (b != &withScratch) {
            withScratch = *b;
            b = &withScratch;
        }
        withScratch.textures[i] = decoded;
    }
    // (GPU-37) HM_UBWC_FASTZERO: ensure any sampled UBWC RT is zeroed before compute reads it
    for (const Texture* t : b->textures) {
        if (t != nullptr && t->compressed() && t->needsUbwcZero()) {
            if (!ensureUbwcZeroed(*t, render::Options{})) return false;
        }
    }
    // (GPU-37) HM_CS_BATCH (default 1): batch consecutive compute dispatches without per-dispatch RB_DONE_TS +
    // CACHE_FLUSH_TS DRAM polls; emit a single CACHE_FLUSH_TS in closeCompute() before render/blit/copy/commit.
    // (GPU-51 Perf #5) HM_CS_HAZARD (default 1): hazard-driven WFI + CACHE_INVALIDATE on RAW/WAW/WAR intervals
    // (by underlying GPU VA range, preserving HM_HEAP_ALIAS safety since aliased textures share one heap Buffer).
    auto csBatchOn = []() {
#ifdef __APPLE__
        static const bool on = [] { const char* e = getenv("HM_CS_BATCH"); return e == nullptr || e[0] == 0 || atoi(e) != 0; }();
        return on;
#else
        const char* e = getenv("HM_CS_BATCH");
        return e == nullptr || e[0] == 0 || atoi(e) != 0;
#endif
    };
    auto csHazardOn = []() {
#ifdef __APPLE__
        static const bool on = [] { const char* e = getenv("HM_CS_HAZARD"); return e == nullptr || e[0] == 0 || atoi(e) != 0; }();
        return on;
#else
        const char* e = getenv("HM_CS_HAZARD");
        return e == nullptr || e[0] == 0 || atoi(e) != 0;
#endif
    };
    auto rangesOverlap = [](const std::vector<CsRange>& a, const std::vector<CsRange>& b) -> bool {
        for (const CsRange& x : a) {
            for (const CsRange& y : b) {
                if (x.lo < y.hi && y.lo < x.hi) return true;
            }
        }
        return false;
    };
    auto addRange = [](std::vector<CsRange>& list, uint64_t lo, uint64_t len) {
        if (len == 0) return;
        const uint64_t hi = lo + len;
        for (const CsRange& r : list) {
            if (r.lo == lo && r.hi == hi) return;
        }
        list.push_back(CsRange{lo, hi});
    };

    // Collect this dispatch's read/write GPU VA intervals (stack-sized for common dispatches).
    std::vector<CsRange> curReads, curWrites;
    curReads.reserve(16);
    curWrites.reserve(8);
    for (size_t i = 0; i < bindings.buffers.size(); i++) {
        const Binding& bb = bindings.buffers[i];
        if (bb.buffer == nullptr) continue;
        const uint64_t lo = bb.buffer->gpuAddress(), len = bb.buffer->length();
        addRange(curReads, lo, len);
        const bool writes = i >= 64 || ((k.bufferWriteMask >> i) & 1ull) != 0;
        if (writes) addRange(curWrites, lo, len);
    }
    if (scratch != nullptr) {
        addRange(curReads, scratch->gpuAddress(), scratch->length());
        addRange(curWrites, scratch->gpuAddress(), scratch->length());
    }
    if (args != nullptr) {
        addRange(curReads, args->gpuAddress(), args->length());
    }
    for (size_t i = 0; i < b->textures.size(); i++) {
        const Texture* t = b->textures[i];
        if (t == nullptr || t->buffer() == nullptr) continue;
        const uint64_t lo = t->buffer()->gpuAddress(), len = t->buffer()->length();
        bool writes = i < kMaxTextureSlots && k.textures[i].kind == kTexImage && k.textures[i].write;
        bool reads = i >= kMaxTextureSlots || k.textures[i].kind != kTexImage || k.textures[i].read || !k.textures[i].write;
        for (const KernelTexture& l : k.textures) {
            if (l.levelOf == i + 1) {
                writes |= l.write != 0;
                reads |= l.read != 0;
            }
        }
        if (reads) addRange(curReads, lo, len);
        if (writes) addRange(curWrites, lo, len);
    }
    if (b != &bindings) {
        for (size_t i = 0; i < bindings.textures.size(); i++) {
            const Texture* t = bindings.textures[i];
            if (t == nullptr || t->buffer() == nullptr || (i < b->textures.size() && b->textures[i] == t)) continue;
            addRange(curReads, t->buffer()->gpuAddress(), t->buffer()->length());
        }
    }

    compute::Options useOpts = options;
    const bool batch = csBatchOn() && options.tail && !options.tailTimestampBit;
    const bool hazard = batch && csHazardOn();
    // (GPU-49 B22b) Compute post-pack shared memory size (matching encodeAny) before comparing csLastShared_.
    const uint32_t rawSharedBytes = std::max(k.sharedSize, b->sharedBytes);
    uint32_t sharedBytes = rawSharedBytes;
    if (options.packed && rawSharedBytes <= compute::kMaxSharedBytes) {
        const uint32_t stride = compute::packedSharedStride(rawSharedBytes);
        const uint64_t scaled = uint64_t(stride) * options.pack[0] * options.pack[1] * options.pack[2];
        sharedBytes = scaled > UINT32_MAX ? UINT32_MAX : uint32_t(scaled);
    }
    // (GPU-49 B22a) Flush dirty UCHE writes to DRAM before a batched dispatch whose CP reads (indirect args or
    // pushed ST6_CONSTANTS UBO ranges) could observe stale DRAM written by an earlier dispatch in the open batch.
    if (csOpen_) {
        bool cpHazard = (args != nullptr && !csBatchWritten_.empty());
        if (!cpHazard && !csBatchWritten_.empty()) {
            for (uint32_t ri = 0; ri < k.numUboRanges && !cpHazard; ri++) {
                const KernelUboRange& r = k.uboRanges[ri];
                if (k.constantDataUbo != 0 && r.block == k.constantDataUbo - 1) continue;
                const uint32_t bufIdx = (k.uboMapped && r.block < kMaxHwUbos) ? k.uboMap[r.block] : r.block;
                if (bufIdx < b->buffers.size() && b->buffers[bufIdx].buffer != nullptr) {
                    const Buffer* uboBuf = b->buffers[bufIdx].buffer;
                    const uint64_t ulo = uboBuf->gpuAddress(), uhi = ulo + uboBuf->length();
                    for (const CsRange& wr : csBatchWritten_) {
                        if (ulo < wr.hi && wr.lo < uhi) {
                            cpHazard = true;
                            break;
                        }
                    }
                }
            }
        }
        if (cpHazard) closeCompute();
    }
    bool preWfi = false;
    bool clearHazardWindow = false;
    if (batch) {
        useOpts.tail = false;
        useOpts.waitAfter = !hazard || args != nullptr;
        if (csOpen_) {
            useOpts.prelude = false;
            useOpts.tpState = false;
            useOpts.marker = false;
            useOpts.invalidateFirst = false;
            if (hazard) {
                const bool rawOrWaw = csBarrierPending_ || rangesOverlap(curReads, csWrittenRanges_) || rangesOverlap(curWrites, csWrittenRanges_);
                const bool war = !rawOrWaw && rangesOverlap(curWrites, csReadRanges_);
                if (rawOrWaw) {
                    preWfi = true;
                    useOpts.invalidate = true;
                    clearHazardWindow = true;
                } else if (war) {
                    preWfi = true;
                    useOpts.invalidate = false;
                    clearHazardWindow = true;
                } else {
                    useOpts.invalidate = false;
                }
            }
            if (csLastProg_ == program && csLastShared_ == sharedBytes && k.pvtmemSize == 0 &&
                options.preloadCap == 0 && options.invalidateCmd && !options.pvtForcePerFiber) {
                useOpts.skipProgram = true;
            }
        }
    } else if (csOpen_) {
        closeCompute();
    }

    // (GPU-51 Perf #5) Compact descriptor piece allocation via TableTaker (256-1024 B instead of 8192 B per dispatch).
    struct CsTableCtx { CommandBuffer* cb; Piece* p; };
    Piece table;
    CsTableCtx tctx{this, &table};
    const compute::Options::TableTaker taker{
        [](void* ctx, uint64_t bytes, uint64_t* gpu, uint8_t** cpu, std::string* w) -> bool {
            auto* c = static_cast<CsTableCtx*>(ctx);
            if (!c->cb->piece(bytes, c->p, w)) {
                *w = "no memory for the descriptors: " + *w;
                return false;
            }
            *gpu = c->p->gpuAddress();
            *cpu = c->p->contents();
            return true;
        },
        &tctx};
    useOpts.taker = &taker;

    // (GPU-51 Perf #5) Encode directly into stream_ when no render pass is open (avoiding temp Stream + packet re-decode).
    // When a render pass IS open, encode into reused scratch_[0] first so a refusal never closes the open render pass.
    bool encoded = false;
    uint64_t capPipeId = 0;
    uint32_t capSlot = 0xffffffffu;
    const bool directEncode = (open_ == nullptr && !capActive && !(profile_ || tuning_));
    if (directEncode) {
        const size_t savedSize = stream_.size();
        stream_.packet(pm4::kNop, nullptr, 0);
        if (preWfi) stream_.waitForIdle();
        encoded = args != nullptr
                      ? compute::encodeIndirect(stream_, k, args->gpuAddress() + offset, loc, *b, immediates, program, 0, nullptr, &why, useOpts)
                      : compute::encode(stream_, k, groups, loc, *b, immediates, program, 0, nullptr, &why, useOpts);
        if (!encoded) {
            stream_.truncate(savedSize);
            return refuseWork(why);
        }
        counts_.dispatches++;
    } else {
        pm4::Stream& tmp = scratch_[0];
        tmp.clear();
        encoded = args != nullptr
                      ? compute::encodeIndirect(tmp, k, args->gpuAddress() + offset, loc, *b, immediates, program, 0, nullptr, &why, useOpts)
                      : compute::encode(tmp, k, groups, loc, *b, immediates, program, 0, nullptr, &why, useOpts);
        if (!encoded) {
            return refuseWork(why);
        }
        counts_.dispatches++;
        closePass();   // a dispatch reads what the draws before it wrote: their pass's tail first
        stampStart(kPassDispatch, groups ? groups[0] : 0, groups ? groups[1] : 0);
        if (capActive) {
            const uint64_t csHash = framecap::hashBytes(k.words, k.numWords * 4ull);
            capPipeId = uint64_t(uintptr_t(&k)) ^ (csHash * 0x9e3779b97f4a7c15ull);
            framecap::PipelineInfo pi;
            pi.pipelineId = capPipeId;
            pi.flags = framecap::kPipeCompute;
            pi.label = k.name != nullptr ? k.name : "";
            pi.fsName = pi.label;
            pi.fsHash = csHash;
            pi.fsWords = k.numWords;
            pi.fsMaxReg = k.maxReg;
            pi.fsMaxHalfReg = k.maxHalfReg;
            pi.fsPvtBytes = k.pvtmemSize;
            pi.fsWaveDoubled = k.doubleThreadsize ? 1u : 0u;
            pi.fsConstLen = k.constlen;
            if (xrUse != b) pi.emulatedFlags |= framecap::kEmuXr;
            if (!ycDecoded_.empty()) pi.emulatedFlags |= framecap::kEmuYcbcr;
            if (pi.emulatedFlags != 0) pi.flags |= framecap::kPipeEmulated;
            cap_->definePipeline(pi);
            capRecordComputeStateIfStandalone(k, bindings, capPipeId);
            capSlot = capStampBefore(false);
        }
        stream_.packet(pm4::kNop, nullptr, 0);
        if (preWfi) stream_.waitForIdle();
        stream_.appendRaw(tmp);
        if (capSlot != 0xffffffffu) capStampAfter(capSlot);
        stampEnd();
    }
    if (batch) {
        if (clearHazardWindow) {
            csReadRanges_.clear();
            csWrittenRanges_.clear();
            csBarrierPending_ = false;
        }
        csOpen_ = true;
        csLastProg_ = program;
        csLastShared_ = sharedBytes;
        const bool didPostWfi = useOpts.waitAfter || (k.instrlen > a6xx::chip().instrCacheSize) ||
                                (useOpts.preloadCap != 0 && k.instrlen > useOpts.preloadCap) || (args != nullptr);
        if (didPostWfi) {
            csReadRanges_.clear();
            csWrittenRanges_.clear();
            csBarrierPending_ = false;
        } else {
            for (const CsRange& r : curReads) addRange(csReadRanges_, r.lo, r.hi - r.lo);
            for (const CsRange& r : curWrites) addRange(csWrittenRanges_, r.lo, r.hi - r.lo);
        }
        for (const CsRange& r : curWrites) addRange(csBatchWritten_, r.lo, r.hi - r.lo);
    }
    for (size_t i = 0; i < bindings.buffers.size(); i++) {
        const Binding& bb = bindings.buffers[i];
        if (bb.buffer != nullptr) {
            const bool writes = i >= 64 || ((k.bufferWriteMask >> i) & 1ull) != 0;
            use(*bb.buffer, writes);
        }
    }
    if (scratch != nullptr) use(*scratch, true);
    if (scratch != nullptr) keepAlive(scratch);   // (redfin hm-int4) CommandQueue::trim may let the queue's go
    if (args != nullptr) use(*args, false);   // the CP reads the counts from it as it runs
    // every texture bound (substituted companion/copy AND original), kept alive until completion
    for (size_t i = 0; i < b->textures.size(); i++) {
        const Texture* t = b->textures[i];
        if (t == nullptr) continue;
        bool writes = i < kMaxTextureSlots && k.textures[i].kind == kTexImage && k.textures[i].write;
        for (const KernelTexture& l : k.textures) writes |= l.levelOf == i + 1 && l.write != 0;   // through a slot of one of its levels
        use(*t->buffer(), writes);
        keep(t->buffer());
    }
    if (b != &bindings) {
        for (size_t i = 0; i < bindings.textures.size(); i++) {
            const Texture* t = bindings.textures[i];
            if (t == nullptr || (i < b->textures.size() && b->textures[i] == t)) continue;
            use(*t->buffer(), false);
            keep(t->buffer());
        }
    }
    if (capActive) {
        framecap::CallRecord dr;
        dr.kind = args != nullptr ? framecap::CallKind::kDispatchIndirect : framecap::CallKind::kDispatch;
        dr.stage = framecap::kStageCs;
        dr.pipelineId = capPipeId;
        dr.stampSlot = capSlot;
        dr.cpuStartNs = capTimer.t0;
        dr.cpuDurNs = capTimer.elapsedNs();
        if (args != nullptr) dr.lowerFlags |= framecap::kLowerIndirect;
        if (xrUse != b) dr.lowerFlags |= framecap::kLowerXr | framecap::kLowerEmulated;
        if (!ycDecoded_.empty()) dr.lowerFlags |= framecap::kLowerYcbcr | framecap::kLowerEmulated;
        if (groups != nullptr) {
            dr.args[0] = groups[0];
            dr.args[1] = groups[1];
            dr.args[2] = groups[2];
        } else {
            dr.args[0] = uint32_t(offset);
            dr.args[1] = uint32_t(offset >> 32);
        }
        dr.args[3] = loc[0];
        dr.args[4] = loc[1];
        dr.args[5] = loc[2];
        dr.name = k.name != nullptr ? k.name : "";
        if (immediates != nullptr && k.numImmediates > 0 && k.constlen > 0) {
            const uint32_t maxB = framecap::maxConstBytes();
            const uint32_t availB = std::min(k.numImmediates * 4u, k.constlen * 16u);
            const size_t nCopy = std::min(maxB, availB);
            if (nCopy > 0) {
                const auto* p = reinterpret_cast<const uint8_t*>(immediates);
                dr.constBytes.assign(p, p + nCopy);
            }
        }
        capLastCallIdx_ = cap_->addCall(std::move(dr));
    }
    return true;
}

void CommandBuffer::computeBarrier() {
    if (csOpen_) csBarrierPending_ = true;
}

void CommandBuffer::closeCompute() {
    if (!csOpen_) return;
    csOpen_ = false;
    csLastProg_ = 0;
    csLastShared_ = 0;
    csReadRanges_.clear();
    csWrittenRanges_.clear();
    csBatchWritten_.clear();
    csBarrierPending_ = false;
    // (GPU-51 Perf #5) Drain any overlapped compute waves before flushing UCHE to DRAM.
    stream_.waitForIdle();
    Piece ts;
    std::string why;
    if (piece(16, &ts, &why)) {
        std::memset(ts.contents(), 0, 16);
        const uint64_t addr = ts.gpuAddress();
        uint32_t ev[4] = {a6xx::CP_EVENT_WRITE_0_EVENT(a6xx::CACHE_FLUSH_TS), uint32_t(addr), uint32_t(addr >> 32), 2};
        stream_.packet(a6xx::CP_EVENT_WRITE, ev, 4);
        uint32_t wait[4] = {0, uint32_t(addr), uint32_t(addr >> 32), 2};
        stream_.packet(a6xx::CP_WAIT_MEM_GTE, wait, 4);
    } else {
        uint32_t ev = a6xx::CP_EVENT_WRITE_0_EVENT(a6xx::CACHE_FLUSH_AND_INV_EVENT);
        stream_.packet(a6xx::CP_EVENT_WRITE, &ev, 1);
    }
    stream_.waitForIdle();
}

}  // namespace hakios::metal
