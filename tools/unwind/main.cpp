// Walks a RAD BugSplat minidump that no debugger on this machine can open.
//
// The game dies at the same address every run, and the dump carries the register set
// and the module table but no PDBs, so the only way to name the frame is to let
// DbgHelp unwind it: x64 unwind data lives in each module's .pdata, which is on disk,
// not in the dump. StackWalk64 does the work; this file just feeds it the dump's
// memory instead of a live process.
//
//     LEUnwind.exe <dump.dmp>

#include <windows.h>
#include <dbghelp.h>

#include <cstdio>
#include <cstring>
#include <iterator>
#include <string>
#include <vector>

namespace {

struct Range {
    std::uint64_t start = 0;
    std::uint64_t size = 0;
    const unsigned char* data = nullptr;
};

struct Module {
    std::uint64_t base = 0;
    std::uint32_t size = 0;
    std::string   path;
    std::string   name;
};

class Dump {
public:
    bool load(const wchar_t* path);
    void release();

    const MINIDUMP_EXCEPTION* exception() const { return &m_exceptionRecord; }
    const CONTEXT& threadContext() const { return m_context; }
    const std::vector<Module>& modules() const { return m_modules; }
    const unsigned char* at(std::uint64_t address, std::size_t size) const;

private:
    HANDLE        m_file = nullptr;
    HANDLE        m_mapping = nullptr;
    const unsigned char* m_base = nullptr;
    MINIDUMP_EXCEPTION m_exceptionRecord{};
    CONTEXT       m_context{};
    std::vector<Module> m_modules;
    std::vector<Range>  m_ranges;
};

Dump* g_dump = nullptr;

std::string narrow(const wchar_t* wide)
{
    if (wide == nullptr) {
        return {};
    }
    char buffer[1024]{};
    const int written = WideCharToMultiByte(CP_UTF8, 0, wide, -1, buffer,
                                            static_cast<int>(std::size(buffer)) - 1,
                                            nullptr, nullptr);
    return written > 0 ? std::string(buffer, static_cast<std::size_t>(written - 1)) : std::string{};
}

bool Dump::load(const wchar_t* path)
{
    m_file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                         FILE_ATTRIBUTE_NORMAL, nullptr);
    if (m_file == INVALID_HANDLE_VALUE) {
        return false;
    }

    LARGE_INTEGER size{};
    if (!GetFileSizeEx(m_file, &size) || size.QuadPart < 4096) {
        return false;
    }

    m_mapping = CreateFileMappingW(m_file, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (m_mapping == nullptr) {
        return false;
    }

    void* view = MapViewOfFile(m_mapping, FILE_MAP_READ, 0, 0, 0);
    if (view == nullptr) {
        return false;
    }
    m_base = static_cast<const unsigned char*>(view);

    const auto* header = reinterpret_cast<const MINIDUMP_HEADER*>(m_base);
    if (header->Signature != MINIDUMP_SIGNATURE) {
        return false;
    }

    bool sawException = false;
    const auto* directory =
        reinterpret_cast<const MINIDUMP_DIRECTORY*>(m_base + header->StreamDirectoryRva);

    for (std::uint32_t i = 0; i < header->NumberOfStreams; ++i) {
        const MINIDUMP_DIRECTORY& entry = directory[i];
        switch (entry.StreamType) {
        case ExceptionStream: {
            const auto* stream =
                reinterpret_cast<const MINIDUMP_EXCEPTION_STREAM*>(m_base + entry.Location.Rva);
            m_exceptionRecord = stream->ExceptionRecord;
            // The thread context is a file RVA, not a memory range: copy it out now.
            const unsigned char* contextBytes = m_base + stream->ThreadContext.Rva;
            if (stream->ThreadContext.DataSize >= sizeof(CONTEXT)) {
                std::memcpy(&m_context, contextBytes, sizeof(CONTEXT));
            }
            sawException = true;
            break;
        }
        case ModuleListStream: {
            const auto* list =
                reinterpret_cast<const MINIDUMP_MODULE_LIST*>(m_base + entry.Location.Rva);
            for (std::uint32_t m = 0; m < list->NumberOfModules; ++m) {
                const MINIDUMP_MODULE& raw = list->Modules[m];
                const auto* nameField =
                    reinterpret_cast<const MINIDUMP_STRING*>(m_base + raw.ModuleNameRva);
                Module module{};
                module.base = raw.BaseOfImage;
                module.size = raw.SizeOfImage;
                module.path = narrow(nameField->Buffer);
                const std::size_t slash = module.path.find_last_of("\\/");
                module.name = slash == std::string::npos ? module.path : module.path.substr(slash + 1);
                m_modules.push_back(std::move(module));
            }
            break;
        }
        case MemoryListStream: {
            const auto* list =
                reinterpret_cast<const MINIDUMP_MEMORY_LIST*>(m_base + entry.Location.Rva);
            for (std::uint32_t m = 0; m < list->NumberOfMemoryRanges; ++m) {
                const MINIDUMP_MEMORY_DESCRIPTOR& raw = list->MemoryRanges[m];
                Range range{};
                range.start = raw.StartOfMemoryRange;
                range.size = raw.Memory.DataSize;
                range.data = m_base + raw.Memory.Rva;
                m_ranges.push_back(range);
            }
            break;
        }
        case Memory64ListStream: {
            const auto* list =
                reinterpret_cast<const MINIDUMP_MEMORY64_LIST*>(m_base + entry.Location.Rva);
            std::uint64_t rva = list->BaseRva;
            for (std::uint64_t m = 0; m < list->NumberOfMemoryRanges; ++m) {
                Range range{};
                range.start = list->MemoryRanges[m].StartOfMemoryRange;
                range.size = list->MemoryRanges[m].DataSize;
                range.data = m_base + rva;
                rva += range.size;
                m_ranges.push_back(range);
            }
            break;
        }
        default:
            break;
        }
    }
    return sawException;
}

void Dump::release()
{
    if (m_base != nullptr) { UnmapViewOfFile(m_base); m_base = nullptr; }
    if (m_mapping != nullptr) { CloseHandle(m_mapping); m_mapping = nullptr; }
    if (m_file != nullptr) { CloseHandle(m_file); m_file = nullptr; }
}

const unsigned char* Dump::at(std::uint64_t address, std::size_t size) const
{
    for (const Range& range : m_ranges) {
        if (address >= range.start && (address + size) <= (range.start + range.size)) {
            return range.data + (address - range.start);
        }
    }
    return nullptr;
}

// DbgHelp reads through this instead of ReadProcessMemory. Missing pages are the norm
// in a minidump -- report the failure rather than inventing bytes, so the unwind stops
// honestly instead of walking into nonsense.
BOOL CALLBACK readDump(HANDLE, DWORD64 address, PVOID buffer, DWORD size, LPDWORD read)
{
    if (read != nullptr) {
        *read = 0;
    }
    if (g_dump == nullptr || buffer == nullptr || size == 0) {
        return FALSE;
    }
    const unsigned char* source = g_dump->at(address, size);
    if (source == nullptr) {
        return FALSE;
    }
    std::memcpy(buffer, source, size);
    if (read != nullptr) {
        *read = size;
    }
    return TRUE;
}

PVOID CALLBACK functionTable(HANDLE process, DWORD64 address)
{
    return SymFunctionTableAccess64(process, address);
}

DWORD64 CALLBACK moduleBase(HANDLE process, DWORD64 address)
{
    return SymGetModuleBase64(process, address);
}

const Module* findModule(const std::vector<Module>& modules, std::uint64_t address)
{
    for (const Module& module : modules) {
        if (address >= module.base && address < module.base + module.size) {
            return &module;
        }
    }
    return nullptr;
}

std::string describe(const std::vector<Module>& modules, std::uint64_t address)
{
    const Module* module = findModule(modules, address);
    if (module == nullptr) {
        char buffer[64]{};
        _snprintf_s(buffer, sizeof(buffer), _TRUNCATE, "0x%llX", static_cast<unsigned long long>(address));
        return buffer;
    }
    char buffer[512]{};
    _snprintf_s(buffer, sizeof(buffer), _TRUNCATE, "%s+0x%llX", module->name.c_str(),
                static_cast<unsigned long long>(address - module->base));
    return buffer;
}

} // namespace

int wmain(int argc, wchar_t** argv)
{
    if (argc < 2) {
        std::printf("usage: LEUnwind.exe <dump.dmp>\n");
        return 2;
    }

    Dump dump;
    if (!dump.load(argv[1])) {
        std::printf("could not read %ls\n", argv[1]);
        return 1;
    }
    g_dump = &dump;

    const MINIDUMP_EXCEPTION* exception = dump.exception();
    std::printf("exception: 0x%08lX\n", exception->ExceptionCode);
    std::printf("address:   %s\n\n", describe(dump.modules(), exception->ExceptionAddress).c_str());

    HANDLE process = GetCurrentProcess();
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_LOAD_ANYTHING);
    if (!SymInitialize(process, nullptr, FALSE)) {
        std::printf("SymInitialize failed: %lu\n", GetLastError());
        return 1;
    }

    for (const Module& module : dump.modules()) {
        if (module.path.empty()) {
            continue;
        }
        if (SymLoadModuleEx(process, nullptr, module.path.c_str(), module.name.c_str(),
                            module.base, module.size, nullptr, 0) == 0) {
            // Not fatal: a module whose image is gone still gets named by the dump table.
        }
    }

    CONTEXT context = dump.threadContext();
    STACKFRAME64 frame{};
    frame.AddrPC.Offset = context.Rip;
    frame.AddrPC.Mode = AddrModeFlat;
    frame.AddrStack.Offset = context.Rsp;
    frame.AddrStack.Mode = AddrModeFlat;
    frame.AddrFrame.Offset = context.Rbp;
    frame.AddrFrame.Mode = AddrModeFlat;

    std::printf("stack:\n");
    for (int depth = 0; depth < 48; ++depth) {
        if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, process, nullptr, &frame, &context,
                         &readDump, &functionTable, &moduleBase, nullptr)) {
            break;
        }
        const std::uint64_t address = frame.AddrPC.Offset;
        if (address == 0) {
            break;
        }

        char symbolBuffer[sizeof(SYMBOL_INFO) + 256]{};
        auto* symbol = reinterpret_cast<SYMBOL_INFO*>(symbolBuffer);
        symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
        symbol->MaxNameLen = 256;

        DWORD64 displacement = 0;
        std::string name = describe(dump.modules(), address);
        if (SymFromAddr(process, address, &displacement, symbol)) {
            name += "  ";
            name += symbol->Name;
            if (displacement != 0) {
                char offset[32]{};
                _snprintf_s(offset, sizeof(offset), _TRUNCATE, "+0x%llX",
                            static_cast<unsigned long long>(displacement));
                name += offset;
            }
        }
        std::printf("  %s\n", name.c_str());
    }

    SymCleanup(process);
    g_dump = nullptr;
    dump.release();
    return 0;
}
