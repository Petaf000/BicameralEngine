// replay_machine.cpp — 機械の指紋を取る。使い方と中身は replay_machine.h。
#include "frame/replay_machine.h"

#include <algorithm>
#include <fstream>
#include <span>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "core/aliases.h"
#include "core/log.h"
#include "core/paths.h"
#include "core/unicode.h"
#include "gpu/com_ptr.h"

namespace bicameral::frame {
    namespace {

        constexpr uint64_t FNV_OFFSET = 14695981039346656037ull;
        constexpr uint64_t FNV_PRIME = 1099511628211ull;
        constexpr size_t READ_CHUNK_BYTES = size_t{1} << 20;

        // FNV-1a(64 ビット)を少しずつ足す(大きいファイルを一度に読まない)
        class StreamHash {
        public:
            void Add(std::span<const char> bytes) {
                for (const char byte : bytes) {
                    m_value ^= static_cast<uint8_t>(byte);
                    m_value *= FNV_PRIME;
                }
            }

            // ファイルの中身を足す。読めなければ false
            [[nodiscard]] bool AddFile(const fs::path& path) {
                std::ifstream file(path, std::ios::binary);
                if (!file)
                    return false;

                std::vector<char> buffer(READ_CHUNK_BYTES);
                while (file) {
                    file.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
                    Add(std::span(buffer.data(), static_cast<size_t>(file.gcount())));
                }

                return file.eof();
            }

            [[nodiscard]] uint64_t Value() const { return m_value; }

        private:
            uint64_t m_value = FNV_OFFSET;
        };

        // 実行中の exe のパス(長いパスでも切り詰めない)。取れなければ空
        fs::path ExecutablePath() {
            std::wstring buffer(MAX_PATH, L'\0');
            for (;;) {
                const DWORD length = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
                if (length == 0)
                    return {};

                if (length < buffer.size()) {
                    buffer.resize(length);
                    return fs::path(buffer);
                }

                buffer.resize(buffer.size() * 2);
            }
        }

        // UTF-8 を limit バイト以下に、文字の途中で切らずに縮める
        std::string TruncateUtf8(std::string text, size_t limit) {
            if (text.size() <= limit)
                return text;

            size_t size = limit;
            while (size > 0 && (static_cast<uint8_t>(text[size]) & 0xC0u) == 0x80u)
                --size;

            text.resize(size);

            return text;
        }

        // --- GPU とドライバ ---

        // device のアダプタの ID・名前・UMD の版。取れなければ false
        bool DescribeAdapter(ID3D12Device* device, save::ReplayMachine& machine) {
            ComPtr<IDXGIFactory4> factory;
            if (device == nullptr || FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))))
                return false;

            ComPtr<IDXGIAdapter1> adapter;
            if (FAILED(factory->EnumAdapterByLuid(device->GetAdapterLuid(), IID_PPV_ARGS(&adapter))))
                return false;

            DXGI_ADAPTER_DESC1 desc{};
            if (FAILED(adapter->GetDesc1(&desc)))
                return false;

            // UMD の版(IDXGIDevice を聞くと版が返る。D3D12 でも返す。取れなければ 0 のまま)
            LARGE_INTEGER umdVersion{};
            if (SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umdVersion)))
                machine.driverVersion = static_cast<uint64_t>(umdVersion.QuadPart);

            machine.software = (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0;
            machine.vendorId = desc.VendorId;
            machine.deviceId = desc.DeviceId;
            machine.subSysId = desc.SubSysId;
            machine.revision = desc.Revision;
            machine.adapterName = TruncateUtf8(ToUtf8(desc.Description), save::REPLAY_MAX_ADAPTER_NAME_BYTES);

            return true;
        }

        // --- エンジン ---

        // exe の横の shaders/ の .cso を、相対パスの順に「相対パス + 0 + 中身」で足す(並びはファイルの列挙の順に依らない)
        uint64_t HashShaders(const fs::path& directory) {
            std::vector<std::pair<std::string, fs::path>> files;
            std::error_code error;
            for (fs::recursive_directory_iterator it(directory, error), end; !error && it != end; it.increment(error)) {
                if (it->is_regular_file(error) && it->path().extension() == L".cso")
                    files.emplace_back(ToUtf8(it->path().lexically_relative(directory).generic_wstring()), it->path());
            }

            rng::sort(files);

            StreamHash hash;
            for (const auto& [relative, path] : files) {
                hash.Add(std::span(relative.data(), relative.size() + 1));  // 区切りの 0 まで
                if (!hash.AddFile(path))
                    Log(Channel::Sim, Level::Warning, "機械の指紋: シェーダーを読めない: {}", relative);
            }

            return files.empty() ? 0 : hash.Value();
        }

    }  // namespace

    save::ReplayMachine MeasureReplayMachine(ID3D12Device* device) {
        save::ReplayMachine machine;
        machine.known = DescribeAdapter(device, machine);
        if (!machine.known)
            Log(Channel::Sim, Level::Warning, "機械の指紋: GPU のアダプタを調べられない(指紋なしで記録・再生する)");

        StreamHash build;
        const fs::path executable = ExecutablePath();
        if (!executable.empty() && build.AddFile(executable))
            machine.engineBuild = build.Value();
        else
            Log(Channel::Sim, Level::Warning, "機械の指紋: 実行ファイルを読めない(ビルドは 0)");

        machine.shaderVersion = HashShaders(ExecutableDirectory() / "shaders");

        return machine;
    }

}  // namespace bicameral::frame
