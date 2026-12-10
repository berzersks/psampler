#pragma once

#include <filesystem>
#include <istream>
#include <streambuf>
#include <string>
#include <string_view>

#include "embedded_data.hpp"

namespace psampler_amd {

class AssetStream final : public std::istream {
public:
    explicit AssetStream(const std::filesystem::path& path) : std::istream(nullptr) {
        const std::string name = path.lexically_normal().generic_string();
        for (const auto& asset : embedded_assets) {
            if (asset.name == name) {
                buffer_.set_data(asset.bytes);
                rdbuf(&buffer_);
                return;
            }
        }
        setstate(std::ios::failbit);
    }

private:
    class Buffer final : public std::streambuf {
    public:
        void set_data(std::string_view data) {
            // The get area borrows read-only bytes. There is no put area.
            auto* start = const_cast<char*>(data.data());
            setg(start, start, start + data.size());
        }
    } buffer_;
};

} // namespace psampler_amd
