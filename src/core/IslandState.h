#pragma once
#include "app/ConfigFile.h"
#include <cmath>

namespace island_state {
using config_file::JsonObject;
using config_file::JsonValueType;
using config_file::ReadResult;
inline constexpr size_t kMaxBytes=4*1024*1024;
inline constexpr int kStyleVersion=267;
// Restrict JSON integers to values that round-trip as doubles, including handles
// and sequence numbers. A malformed value must never poison future sequences.
inline uint64_t Unsigned(double value, uint64_t max=9007199254740991ULL) noexcept {
    return value>=0 && value<=static_cast<double>(max) && std::trunc(value)==value
        ? static_cast<uint64_t>(value) : 0;
}
inline int Position(double value) noexcept {
    return value>=-1000000 && value<=1000000 && std::trunc(value)==value ? static_cast<int>(value) : -1;
}

class Document {
    config_file::Observation observed{kMaxBytes};
    bool writable=false;
public:
    ReadResult Load(const std::wstring& path,JsonObject& obj) {
        writable=false;
        const auto status=observed.Capture(path,obj);
        if(status==ReadResult::Missing) { writable=true; return status; }
        if(status!=ReadResult::Complete) return status;
        if(obj.HasKey(L"uiStyleVersion")) {
            const auto v=obj.Lookup(L"uiStyleVersion");
            if(v.ValueType()!=JsonValueType::Number || !(v.GetNumber()>=0 && v.GetNumber()<=kStyleVersion) ||
                std::trunc(v.GetNumber())!=v.GetNumber()) return ReadResult::Unsupported;
        }
        for(const auto key:{L"shelvedFiles",L"likedTracks"}) {
            if(!obj.HasKey(key)) continue;
            if(obj.Lookup(key).ValueType()!=JsonValueType::Array) return ReadResult::Unsupported;
            for(const auto& entry:obj.GetNamedArray(key))
                if(entry.ValueType()!=JsonValueType::String) return ReadResult::Unsupported;
        }
        writable=true;
        return status;
    }
    // Reuse the original JSON so extension fields survive every round trip.
    // When the file changed under us, leave the other writer's bytes untouched.
    template<typename Update>
    bool Save(const std::wstring& path,Update update) {
        if (!writable) return false;
        JsonObject out;
        if(observed.status!=ReadResult::Missing && config_file::Parse(observed.bytes,out)!=ReadResult::Complete) return false;
        update(out);
        auto bytes=winrt::to_string(out.Stringify());
        if(bytes.empty() || bytes.size()>kMaxBytes || !observed.Commit(path,bytes)) return false;
        observed.bytes=std::move(bytes);
        observed.status=ReadResult::Complete;
        return true;
    }
};
} // namespace island_state
