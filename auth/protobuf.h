#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

class ProtobufWriter {
public:
    void add_string(std::uint32_t field, std::string_view value);
    void add_bytes(std::uint32_t field, const std::vector<std::uint8_t>& value);
    void add_varint_field(std::uint32_t field, std::uint64_t value);
    void add_fixed64(std::uint32_t field, std::uint64_t value);
    void add_bool(std::uint32_t field, bool value);

    [[nodiscard]] const std::vector<std::uint8_t>& bytes() const noexcept { return buffer_; }

private:
    std::vector<std::uint8_t> buffer_;

    void add_varint(std::uint64_t value);
    void add_tag(std::uint32_t field, std::uint32_t wire_type);
};

class ProtobufReader {
public:
    explicit ProtobufReader(std::string_view bytes);

    [[nodiscard]] bool next(std::uint32_t& field, std::uint32_t& wire);
    [[nodiscard]] bool read_varint(std::uint64_t& value);
    [[nodiscard]] bool read_string(std::string& value);
    [[nodiscard]] bool read_bytes(std::vector<std::uint8_t>& value);
    [[nodiscard]] bool read_fixed64(std::uint64_t& value);
    [[nodiscard]] bool skip(std::uint32_t wire);
    [[nodiscard]] bool ok() const noexcept { return valid_; }

private:
    std::string_view data_;
    std::size_t position_ = 0;
    bool valid_ = true;
};
