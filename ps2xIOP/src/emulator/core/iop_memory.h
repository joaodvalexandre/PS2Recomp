#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ps2x::iop::detail
{
    class IopMemory
    {
    public:
        static constexpr uint32_t RamSize = 2u * 1024u * 1024u;
        static constexpr uint32_t ScratchBase = 0x1F800000u;
        static constexpr uint32_t ScratchSize = 0x400u;
        static constexpr uint32_t HardwareBase = 0x1F801000u;
        static constexpr uint32_t HardwareEnd = 0x1F900000u;
        static constexpr uint32_t Spu2Base = 0x1F900000u;
        static constexpr uint32_t Spu2End = 0x1FA00000u;
        static constexpr uint32_t SifBase = 0x1D000000u;
        static constexpr uint32_t SifEnd = 0x1D001000u;
        static constexpr uint32_t HeapBase = 0x00120000u;
        static constexpr uint32_t HeapLimit = 0x001F0000u;

        struct Allocation
        {
            uint32_t address = 0;
            uint32_t size = 0;
        };

        struct DmaStart
        {
            int irq = 0;
            uint64_t delayCycles = 0;
        };

        IopMemory();

        void reset();

        // MKSM: the RAM accesses (the interpreter's fetch, loads and stores) are inline; scratchpad, hardware and
        // unaligned words go to the out-of-line functions
        [[nodiscard]] uint8_t read8(uint32_t address) const
        {
            const uint32_t phys = physicalAddress(address);
            return phys < RamSize ? m_ram[phys] : readSlow8(address);
        }
        [[nodiscard]] uint16_t read16(uint32_t address) const
        {
            const uint32_t phys = physicalAddress(address);
            if (phys + 1u >= RamSize)
                return readSlow16(address);
            uint16_t value;
            std::memcpy(&value, m_ram.data() + phys, sizeof(value));
            return value;
        }
        [[nodiscard]] uint32_t read32(uint32_t address) const
        {
            const uint32_t phys = physicalAddress(address);
            if ((phys & 3u) != 0u || phys >= RamSize)
                return readSlow32(address);
            uint32_t value;
            std::memcpy(&value, m_ram.data() + phys, sizeof(value));
            return value;
        }
        void write8(uint32_t address, uint8_t value)
        {
            const uint32_t phys = physicalAddress(address);
            if (phys >= RamSize)
                return writeSlow8(address, value);
            m_ram[phys] = value;
            m_owned[phys] = 1u;
        }
        void write16(uint32_t address, uint16_t value)
        {
            const uint32_t phys = physicalAddress(address);
            if (phys + 1u >= RamSize)
                return writeSlow16(address, value);
            std::memcpy(m_ram.data() + phys, &value, sizeof(value));
            std::memset(m_owned.data() + phys, 1, sizeof(value));
        }
        void write32(uint32_t address, uint32_t value)
        {
            const uint32_t phys = physicalAddress(address);
            if ((phys & 3u) != 0u || phys >= RamSize)
                return writeSlow32(address, value);
            std::memcpy(m_ram.data() + phys, &value, sizeof(value));
            std::memset(m_owned.data() + phys, 1, sizeof(value));
        }

        [[nodiscard]] bool readRam(uint32_t address, void *destination, size_t size) const;
        [[nodiscard]] bool writeRam(uint32_t address, const void *source, size_t size);
        [[nodiscard]] bool zeroRam(uint32_t address, size_t size);
        [[nodiscard]] bool ownsRamRange(uint32_t address, size_t size) const;
        [[nodiscard]] bool isHardwareAddress(uint32_t address) const;
        [[nodiscard]] std::string readString(uint32_t address, size_t limit = 1024u) const;

        [[nodiscard]] uint32_t allocate(uint32_t size, uint32_t alignment = 16u, std::optional<uint32_t> fixed = std::nullopt);
        [[nodiscard]] bool freeAllocation(uint32_t address);
        [[nodiscard]] uint32_t maxFreeMemory() const;
        [[nodiscard]] std::optional<Allocation> allocationContaining(uint32_t address) const;

        [[nodiscard]] uint32_t interruptStatus() const noexcept { return m_interruptStatus; }
        [[nodiscard]] uint32_t interruptMask() const noexcept { return m_interruptMask; }
        [[nodiscard]] uint32_t interruptControl() const noexcept { return m_interruptControl; }
        void setInterruptStatus(uint32_t value) noexcept { m_interruptStatus = value; }
        void setInterruptMask(uint32_t value) noexcept { m_interruptMask = value; }
        void setInterruptControl(uint32_t value) noexcept { m_interruptControl = value & 1u; }

        // MKSM: writes the IOP's code made to the SPU2's registers (0x1F900000..): the native libsd never makes any, so
        // a count above zero means a driver or a LIBSD.IRX export that has no native form (sceSdProcBatch) ran past
        // the sound core. The first 32 are kept (physical address, value).
        [[nodiscard]] uint64_t spu2RegisterWrites() const noexcept { return m_spu2RegisterWrites; }
        [[nodiscard]] const std::vector<std::pair<uint32_t, uint32_t>> &spu2RegisterWriteLog() const noexcept
        {
            return m_spu2WriteLog;
        }

        [[nodiscard]] std::optional<DmaStart> takeDmaStart() noexcept;
        [[nodiscard]] bool dmaStartPending() const noexcept { return m_dmaStart.has_value(); } // MKSM
        [[nodiscard]] std::span<const uint8_t> ram() const noexcept { return m_ram; }

        [[nodiscard]] static uint32_t physicalAddress(uint32_t address) noexcept { return address & 0x1FFFFFFFu; }

    private:
        [[nodiscard]] uint8_t readSlow8(uint32_t address) const;
        [[nodiscard]] uint16_t readSlow16(uint32_t address) const;
        [[nodiscard]] uint32_t readSlow32(uint32_t address) const;
        void writeSlow8(uint32_t address, uint8_t value);
        void writeSlow16(uint32_t address, uint16_t value);
        void writeSlow32(uint32_t address, uint32_t value);
        [[nodiscard]] uint32_t readHardware32(uint32_t address) const;
        void writeHardware32(uint32_t address, uint32_t value);
        void markOwned(uint32_t address, size_t size);

        std::vector<uint8_t> m_ram;
        std::vector<uint8_t> m_owned;
        std::vector<uint8_t> m_scratch;
        std::unordered_map<uint32_t, uint32_t> m_hardware;
        uint64_t m_spu2RegisterWrites = 0;                      // MKSM
        std::vector<std::pair<uint32_t, uint32_t>> m_spu2WriteLog; // MKSM
        std::vector<Allocation> m_allocations;
        uint32_t m_heapCursor = HeapBase;
        uint32_t m_interruptStatus = 0;
        uint32_t m_interruptMask = 0;
        uint32_t m_interruptControl = 1;
        std::optional<DmaStart> m_dmaStart;
    };
}
