#include "auth/protobuf.h"

void ProtobufWriter::add_varint(std::uint64_t value) {
    while (value >= 0x80) {
        buffer_.push_back(static_cast<std::uint8_t>(value | 0x80));
        value >>= 7;
    }
    buffer_.push_back(static_cast<std::uint8_t>(value));
}

void ProtobufWriter::add_tag(std::uint32_t field, std::uint32_t wire_type) {
    add_varint((static_cast<std::uint64_t>(field) << 3) | wire_type);
}

void ProtobufWriter::add_string(std::uint32_t field, std::string_view value) {
    add_tag(field, 2);
    add_varint(value.size());
    buffer_.insert(buffer_.end(), value.begin(), value.end());
}

void ProtobufWriter::add_bytes(std::uint32_t field, const std::vector<std::uint8_t>& value) {
    add_tag(field, 2);
    add_varint(value.size());
    buffer_.insert(buffer_.end(), value.begin(), value.end());
}

void ProtobufWriter::add_varint_field(std::uint32_t field, std::uint64_t value) {
    add_tag(field, 0);
    add_varint(value);
}

void ProtobufWriter::add_fixed64(std::uint32_t field, std::uint64_t value) {
    add_tag(field, 1);
    for (int i = 0; i < 8; ++i) {
        buffer_.push_back(static_cast<std::uint8_t>(value & 0xff));
        value >>= 8;
    }
}

void ProtobufWriter::add_bool(std::uint32_t field, bool value) { add_varint_field(field, value ? 1 : 0); }

ProtobufReader::ProtobufReader(std::string_view bytes) : data_(bytes) {}

bool ProtobufReader::read_varint(std::uint64_t& value) {
    value = 0;
    int shift = 0;
    while (position_ < data_.size() && shift < 64) {
        const auto byte = static_cast<std::uint8_t>(data_[position_++]);
        value |= (static_cast<std::uint64_t>(byte & 0x7f) << shift);
        if ((byte & 0x80) == 0) return true;
        shift += 7;
    }
    valid_ = false;
    return false;
}

bool ProtobufReader::next(std::uint32_t& field, std::uint32_t& wire) {
    if (position_ >= data_.size()) return false;
    std::uint64_t tag = 0;
    if (!read_varint(tag)) return false;
    field = static_cast<std::uint32_t>(tag >> 3);
    wire = static_cast<std::uint32_t>(tag & 0x7);
    return true;
}

bool ProtobufReader::read_bytes(std::vector<std::uint8_t>& value) {
    std::uint64_t length = 0;
    if (!read_varint(length) || position_ + length > data_.size()) {
        valid_ = false;
        return false;
    }
    value.assign(data_.begin() + static_cast<std::ptrdiff_t>(position_),
                 data_.begin() + static_cast<std::ptrdiff_t>(position_ + length));
    position_ += static_cast<std::size_t>(length);
    return true;
}

bool ProtobufReader::read_string(std::string& value) {
    std::vector<std::uint8_t> bytes;
    if (!read_bytes(bytes)) return false;
    value.assign(bytes.begin(), bytes.end());
    return true;
}

bool ProtobufReader::read_fixed64(std::uint64_t& value) {
    if (position_ + 8 > data_.size()) {
        valid_ = false;
        return false;
    }
    value = 0;
    for (int i = 0; i < 8; ++i) {
        value |= static_cast<std::uint64_t>(static_cast<std::uint8_t>(data_[position_++])) << (8 * i);
    }
    return true;
}

bool ProtobufReader::skip(std::uint32_t wire) {
    std::uint64_t value = 0;
    std::vector<std::uint8_t> bytes;
    switch (wire) {
        case 0: return read_varint(value);
        case 1: return read_fixed64(value);
        case 2: return read_bytes(bytes);
        case 5:
            if (position_ + 4 > data_.size()) {
                valid_ = false;
                return false;
            }
            position_ += 4;
            return true;
        default:
            valid_ = false;
            return false;
    }
}
