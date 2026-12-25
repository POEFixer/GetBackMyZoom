// The game process with only the rights patching needs, the layout of its main image
// (from the PE headers in the game's memory), and checked reads and writes. Used only
// on the patcher's worker thread.
#pragma once

#include "LocText.h"
#include "Pattern.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include <Windows.h>

namespace Gbmz {

struct ImageSection {
    uint32_t rva = 0;
    uint32_t size = 0;            // virtual size
    uint32_t characteristics = 0;
    bool Executable() const { return (characteristics & IMAGE_SCN_MEM_EXECUTE) != 0; }
    bool Readable() const { return (characteristics & IMAGE_SCN_MEM_READ) != 0; }
};

struct ImageLayout {
    uintptr_t base = 0;
    uint32_t  sizeOfImage = 0;
    uint32_t  timeDateStamp = 0;
    std::vector<ImageSection> sections;

    // The section holding [addr, addr + size), or nullptr.
    const ImageSection* SectionOf(uintptr_t addr, size_t size) const;
};

// What a write over known bytes left in the game.
enum class WriteOutcome {
    Done,     // the new bytes are in place
    Nothing,  // the bytes from before are
    Partly,   // a mix of the two: ours to undo
    Foreign,  // something else wrote there meanwhile: not ours to touch
    Unknown,  // the memory cannot be read
};

// Judges a write that reported a failure by the bytes found afterwards.
WriteOutcome JudgeWrite(const std::vector<uint8_t>& found, const std::vector<uint8_t>& before,
                        const std::vector<uint8_t>& bytes);

class GameProcess {
public:
    GameProcess() = default;
    GameProcess(const GameProcess&) = delete;
    GameProcess& operator=(const GameProcess&) = delete;
    ~GameProcess() { Close(); }

    // Opens `pid` and reads the PE layout of the module at `imageBase`. `error` gets a
    // sentence for the UI.
    bool Open(DWORD pid, uintptr_t imageBase, LocText& error);
    void Close();

    bool  IsOpen() const { return m_handle != nullptr; }
    bool  IsAlive() const;
    DWORD Pid() const { return m_pid; }
    const ImageLayout& Layout() const { return m_layout; }

    bool Read(uintptr_t addr, void* buffer, size_t size) const;

    // Refuses an address outside the image or in a section of the other kind than
    // `code` says. Lifts the page protection only for the write and reads the bytes
    // back: false does not mean that nothing was written (Replace tells).
    bool Write(uintptr_t addr, const void* data, size_t size, bool code, LocText& error) const;

    // Writes `bytes` over `before` (same size). When Write reports a failure, the
    // memory is read again: the write may have landed all the same, or in part.
    // `found` then holds what is there now (empty: unreadable), `error` why.
    WriteOutcome Replace(uintptr_t addr, const std::vector<uint8_t>& before, const std::vector<uint8_t>& bytes,
                         bool code, std::vector<uint8_t>& found, LocText& error) const;

    // Copies every executable section of the image; unreadable pages are zero-filled
    // and flagged. False when stopped or nothing was read.
    bool ReadExecutableSections(std::vector<ScanRegion>& out, const std::atomic<bool>& stop) const;

private:
    bool ReadLayout(LocText& error);

    HANDLE      m_handle = nullptr;
    DWORD       m_pid = 0;
    ImageLayout m_layout;
};

} // namespace Gbmz
