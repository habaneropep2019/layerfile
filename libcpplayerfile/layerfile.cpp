/************************************************************************************
 * (C) Copyright 2026 Alec Bloss
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the* GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, see
 * <https://www.gnu.org/licenses/>.
 ************************************************************************************/

#include "layerfile.hpp"

#include <iostream>
#include <fstream>
#include <sstream>
#include <memory>
#include <set>
#include <ctime>
#include <cstring>
#include <algorithm>

// Platform-specific compression backend selection
#ifdef _WIN32
#include "miniz.h"
#else
#include <zlib.h>
#endif

namespace lyr {

    // =====================================================================
    // Exceptions
    // =====================================================================
    LayerfileError::LayerfileError(const std::string& msg) : std::runtime_error(msg) {}
    LayerfileV1Error::LayerfileV1Error(const std::string& msg) : LayerfileError(msg) {}
    StakeValidationError::StakeValidationError(const std::string& msg) : LayerfileError(msg) {}
    StakeInUseError::StakeInUseError(const std::string& msg) : LayerfileError(msg) {}
    LayerValidationError::LayerValidationError(const std::string& msg) : LayerfileError(msg) {}
    MetadataValidationError::MetadataValidationError(const std::string& msg) : LayerfileError(msg) {}

    // =====================================================================
    // Utilities & Warning Callback
    // =====================================================================
    int64_t current_epoch() {
        return static_cast<int64_t>(std::time(nullptr));
    }

    void default_warning_handler(const std::string& msg) {
        std::cerr << "[LayerfileUserWarning] " << msg << std::endl;
    }

    namespace {
        const uint32_t kBinFormatVersion = 1;

        inline bool host_is_little_endian() {
            const uint16_t test = 1;
            return *reinterpret_cast<const uint8_t*>(&test) == 1;
        }

        inline uint16_t read_u16_le(const uint8_t* p) {
            return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
        }

        inline uint32_t read_u32_le(const uint8_t* p) {
            return static_cast<uint32_t>(p[0]) |
            (static_cast<uint32_t>(p[1]) << 8) |
            (static_cast<uint32_t>(p[2]) << 16) |
            (static_cast<uint32_t>(p[3]) << 24);
        }

        inline void append_u32_le(std::string& out, uint32_t v) {
            char b[4] = {
                static_cast<char>(v & 0xFF),
                static_cast<char>((v >> 8) & 0xFF),
                static_cast<char>((v >> 16) & 0xFF),
                static_cast<char>((v >> 24) & 0xFF)
            };
            out.append(b, 4);
        }

        inline void append_64bit_array_le(std::string& out, const void* src, size_t count) {
            if (count == 0) return;
            const size_t byte_len = count * 8;
            if (host_is_little_endian()) {
                out.append(static_cast<const char*>(src), byte_len);
            } else {
                const uint8_t* p = static_cast<const uint8_t*>(src);
                for (size_t i = 0; i < count; ++i) {
                    char b[8];
                    for (int k = 0; k < 8; ++k) {
                        b[k] = static_cast<char>(p[i * 8 + (7 - k)]);
                    }
                    out.append(b, 8);
                }
            }
        }

        inline void read_64bit_array_le(const uint8_t* src, void* dst, size_t count) {
            if (count == 0) return;
            const size_t byte_len = count * 8;
            if (host_is_little_endian()) {
                std::memcpy(dst, src, byte_len);
            } else {
                uint8_t* out = static_cast<uint8_t*>(dst);
                for (size_t i = 0; i < count; ++i) {
                    for (int k = 0; k < 8; ++k) {
                        out[i * 8 + k] = src[i * 8 + (7 - k)];
                    }
                }
            }
        }

        std::string column_type_to_string(ColumnType t) {
            switch (t) {
                case ColumnType::Float64: return "float64";
                case ColumnType::Int64:   return "int64";
                case ColumnType::UInt8:   return "uint8";
                case ColumnType::String:  return "string";
                case ColumnType::Json:    return "json";
            }
            return "float64";
        }

        ColumnType column_type_from_string(const std::string& s) {
            if (s == "float64") return ColumnType::Float64;
            if (s == "int64")   return ColumnType::Int64;
            if (s == "uint8")   return ColumnType::UInt8;
            if (s == "string")  return ColumnType::String;
            if (s == "json")    return ColumnType::Json;
            throw LayerValidationError("Unsupported binary column type: '" + s + "'");
        }

        // -----------------------------------------------------------------
        // JSON Helpers (JsonCpp)
        // -----------------------------------------------------------------
        Json::Value parse_json_string(const std::string& raw, const std::string& context_name) {
            Json::CharReaderBuilder builder;
            builder["collectComments"] = false;
            std::unique_ptr<Json::CharReader> reader(builder.newCharReader());

            Json::Value root;
            std::string errs;
            const char* begin = raw.data();
            const char* end = begin + raw.size();

            if (!reader->parse(begin, end, &root, &errs)) {
                throw LayerfileError("Corrupted JSON in '" + context_name + "': " + errs);
            }
            return root;
        }

        std::string serialize_json(const Json::Value& val) {
            Json::StreamWriterBuilder builder;
            builder["indentation"] = "    ";
            builder["commentStyle"] = "None";
            return Json::writeString(builder, val);
        }

        std::string serialize_json_compact(const Json::Value& val) {
            Json::StreamWriterBuilder builder;
            builder["indentation"] = "";
            builder["commentStyle"] = "None";
            return Json::writeString(builder, val);
        }

        // -----------------------------------------------------------------
        // Cross-Platform ZIP Abstraction
        // -----------------------------------------------------------------
        #ifdef _WIN32

        class ZipReader {
        private:
            mz_zip_archive zip_;
        public:
            explicit ZipReader(const std::string& filepath) {
                std::memset(&zip_, 0, sizeof(zip_));
                if (!mz_zip_reader_init_file(&zip_, filepath.c_str(), 0)) {
                    throw LayerfileError("'" + filepath + "' is not a valid Layerfile v2 ZIP archive.");
                }
            }

            ~ZipReader() {
                mz_zip_reader_end(&zip_);
            }

            bool has_file(const std::string& internal_path) {
                return mz_zip_reader_locate_file(&zip_, internal_path.c_str(), nullptr, 0) >= 0;
            }

            std::string read_file(const std::string& internal_path) {
                size_t uncomp_size = 0;
                void* p = mz_zip_reader_extract_file_to_heap(&zip_, internal_path.c_str(), &uncomp_size, 0);
                if (!p) {
                    throw LayerfileError("Missing or unreadable archive entry: '" + internal_path + "'");
                }
                std::string content(static_cast<const char*>(p), uncomp_size);
                mz_free(p);
                return content;
            }
        };

        class ZipWriter {
        private:
            mz_zip_archive zip_;
            bool finalized_;
        public:
            explicit ZipWriter(const std::string& filepath) : finalized_(false) {
                std::memset(&zip_, 0, sizeof(zip_));
                if (!mz_zip_writer_init_file(&zip_, filepath.c_str(), 0)) {
                    throw LayerfileError("Failed to initialize ZIP writer for '" + filepath + "'.");
                }
            }

            ~ZipWriter() {
                mz_zip_writer_end(&zip_);
            }

            void add_file(const std::string& internal_path, const std::string& content) {
                if (!mz_zip_writer_add_mem(&zip_, internal_path.c_str(),
                    content.data(), content.size(), MZ_DEFAULT_COMPRESSION)) {
                    throw LayerfileError("Failed to write '" + internal_path + "' to archive.");
                    }
            }

            void finalize() {
                if (!finalized_) {
                    if (!mz_zip_writer_finalize_archive(&zip_)) {
                        throw LayerfileError("Failed to finalize ZIP archive.");
                    }
                    finalized_ = true;
                }
            }
        };

        #else // Linux / POSIX using <zlib.h>

        inline void write_le16(std::ostream& os, uint16_t v) {
            char b[2] = { static_cast<char>(v & 0xFF), static_cast<char>((v >> 8) & 0xFF) };
            os.write(b, 2);
        }

        inline void write_le32(std::ostream& os, uint32_t v) {
            char b[4] = {
                static_cast<char>(v & 0xFF),
                static_cast<char>((v >> 8) & 0xFF),
                static_cast<char>((v >> 16) & 0xFF),
                static_cast<char>((v >> 24) & 0xFF)
            };
            os.write(b, 4);
        }

        class ZipReader {
        private:
            struct EntryMeta {
                uint16_t method;
                uint32_t crc;
                uint32_t comp_size;
                uint32_t uncomp_size;
                uint32_t local_header_offset;
            };

            std::vector<uint8_t> buf_;
            std::map<std::string, EntryMeta> entries_;

        public:
            explicit ZipReader(const std::string& filepath) {
                std::ifstream f(filepath.c_str(), std::ios::binary | std::ios::ate);
                if (!f.is_open()) {
                    throw LayerfileError("Unable to open file: '" + filepath + "'");
                }
                std::streamsize size = f.tellg();
                if (size < 22) {
                    throw LayerfileError("'" + filepath + "' is not a valid Layerfile v2 ZIP archive.");
                }
                f.seekg(0, std::ios::beg);
                buf_.resize(static_cast<size_t>(size));
                if (!f.read(reinterpret_cast<char*>(buf_.data()), size)) {
                    throw LayerfileError("Failed to read file: '" + filepath + "'");
                }

                size_t max_back = buf_.size() > 65557 ? buf_.size() - 65557 : 0;
                size_t eocd_pos = std::string::npos;
                for (size_t i = buf_.size() - 22; ; --i) {
                    if (read_u32_le(&buf_[i]) == 0x06054b50) {
                        eocd_pos = i;
                        break;
                    }
                    if (i == max_back) break;
                }
                if (eocd_pos == std::string::npos) {
                    throw LayerfileError("'" + filepath + "' is not a valid Layerfile v2 ZIP archive (Missing EOCD).");
                }

                uint16_t total_entries = read_u16_le(&buf_[eocd_pos + 10]);
                uint32_t cd_offset = read_u32_le(&buf_[eocd_pos + 16]);

                size_t pos = cd_offset;
                for (uint16_t i = 0; i < total_entries; ++i) {
                    if (pos + 46 > buf_.size() || read_u32_le(&buf_[pos]) != 0x02014b50) {
                        throw LayerfileError("Corrupted Central Directory in '" + filepath + "'.");
                    }
                    EntryMeta meta;
                    meta.method              = read_u16_le(&buf_[pos + 10]);
                    meta.crc                 = read_u32_le(&buf_[pos + 16]);
                    meta.comp_size           = read_u32_le(&buf_[pos + 20]);
                    meta.uncomp_size         = read_u32_le(&buf_[pos + 24]);
                    uint16_t name_len        = read_u16_le(&buf_[pos + 28]);
                    uint16_t extra_len       = read_u16_le(&buf_[pos + 30]);
                    uint16_t comment_len     = read_u16_le(&buf_[pos + 32]);
                    meta.local_header_offset = read_u32_le(&buf_[pos + 42]);

                    if (pos + 46 + name_len > buf_.size()) {
                        throw LayerfileError("Corrupted Central Directory filename in '" + filepath + "'.");
                    }
                    std::string name(reinterpret_cast<const char*>(&buf_[pos + 46]), name_len);
                    entries_[name] = meta;
                    pos += 46 + name_len + extra_len + comment_len;
                }
            }

            bool has_file(const std::string& internal_path) const {
                return entries_.find(internal_path) != entries_.end();
            }

            std::string read_file(const std::string& internal_path) const {
                std::map<std::string, EntryMeta>::const_iterator it = entries_.find(internal_path);
                if (it == entries_.end()) {
                    throw LayerfileError("Missing archive entry: '" + internal_path + "'");
                }
                const EntryMeta& meta = it->second;
                size_t lh_pos = meta.local_header_offset;

                if (lh_pos + 30 > buf_.size() || read_u32_le(&buf_[lh_pos]) != 0x04034b50) {
                    throw LayerfileError("Corrupted Local File Header for '" + internal_path + "'.");
                }

                uint16_t name_len  = read_u16_le(&buf_[lh_pos + 26]);
                uint16_t extra_len = read_u16_le(&buf_[lh_pos + 28]);
                size_t data_pos    = lh_pos + 30 + name_len + extra_len;

                if (data_pos + meta.comp_size > buf_.size()) {
                    throw LayerfileError("Truncated data stream for '" + internal_path + "'.");
                }

                std::string output;
                if (meta.method == 0) {
                    output.assign(reinterpret_cast<const char*>(&buf_[data_pos]), meta.comp_size);
                } else if (meta.method == 8) {
                    output.resize(meta.uncomp_size);
                    z_stream strm;
                    std::memset(&strm, 0, sizeof(strm));
                    if (inflateInit2(&strm, -MAX_WBITS) != Z_OK) {
                        throw LayerfileError("zlib inflateInit2 failed for '" + internal_path + "'.");
                    }

                    size_t in_remaining = meta.comp_size;
                    size_t out_remaining = meta.uncomp_size;
                    const Bytef* next_in = reinterpret_cast<const Bytef*>(&buf_[data_pos]);
                    Bytef* next_out = reinterpret_cast<Bytef*>(output.empty() ? nullptr : &output[0]);

                    int ret = Z_OK;
                    while (ret == Z_OK && (in_remaining > 0 || out_remaining > 0)) {
                        uInt in_chunk = static_cast<uInt>(std::min<size_t>(in_remaining, 0x40000000ULL));
                        uInt out_chunk = static_cast<uInt>(std::min<size_t>(out_remaining, 0x40000000ULL));
                        strm.next_in = const_cast<Bytef*>(next_in);
                        strm.avail_in = in_chunk;
                        strm.next_out = next_out;
                        strm.avail_out = out_chunk;

                        ret = inflate(&strm, Z_NO_FLUSH);
                        size_t in_used = in_chunk - strm.avail_in;
                        size_t out_used = out_chunk - strm.avail_out;
                        next_in += in_used;
                        in_remaining -= in_used;
                        next_out += out_used;
                        out_remaining -= out_used;

                        if (ret == Z_OK && in_used == 0 && out_used == 0) break;
                    }
                    inflateEnd(&strm);

                    if (ret != Z_STREAM_END) {
                        throw LayerfileError("zlib decompression error for '" + internal_path + "'.");
                    }
                } else {
                    throw LayerfileError("Unsupported ZIP compression method in '" + internal_path + "'.");
                }

                uLong calc_crc = crc32(0L, Z_NULL, 0);
                const Bytef* crc_ptr = reinterpret_cast<const Bytef*>(output.data());
                size_t crc_rem = output.size();
                while (crc_rem > 0) {
                    uInt chunk = static_cast<uInt>(std::min<size_t>(crc_rem, 0x40000000ULL));
                    calc_crc = crc32(calc_crc, crc_ptr, chunk);
                    crc_ptr += chunk;
                    crc_rem -= chunk;
                }
                if (static_cast<uint32_t>(calc_crc) != meta.crc) {
                    throw LayerfileError("CRC32 mismatch in '" + internal_path + "'.");
                }

                return output;
            }
        };

        class ZipWriter {
        private:
            struct WrittenEntry {
                std::string name;
                uint32_t crc;
                uint32_t comp_size;
                uint32_t uncomp_size;
                uint32_t offset;
            };

            std::ofstream out_;
            std::vector<WrittenEntry> entries_;
            bool finalized_;

        public:
            explicit ZipWriter(const std::string& filepath)
            : out_(filepath.c_str(), std::ios::binary | std::ios::trunc), finalized_(false) {
                if (!out_.is_open()) {
                    throw LayerfileError("Failed to initialize ZIP writer for '" + filepath + "'.");
                }
            }

            ~ZipWriter() {
                if (out_.is_open()) {
                    out_.close();
                }
            }

            void add_file(const std::string& internal_path, const std::string& content) {
                uLong file_crc = crc32(0L, Z_NULL, 0);
                const Bytef* crc_ptr = reinterpret_cast<const Bytef*>(content.data());
                size_t crc_rem = content.size();
                while (crc_rem > 0) {
                    uInt chunk = static_cast<uInt>(std::min<size_t>(crc_rem, 0x40000000ULL));
                    file_crc = crc32(file_crc, crc_ptr, chunk);
                    crc_ptr += chunk;
                    crc_rem -= chunk;
                }

                z_stream strm;
                std::memset(&strm, 0, sizeof(strm));
                if (deflateInit2(&strm, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
                    throw LayerfileError("zlib deflateInit2 failed for '" + internal_path + "'.");
                }

                uLong bound = deflateBound(&strm, static_cast<uLong>(content.size()));
                std::vector<uint8_t> comp_buf(bound > 0 ? bound : 16);

                strm.next_in   = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(content.data()));
                strm.avail_in  = static_cast<uInt>(content.size());
                strm.next_out  = comp_buf.data();
                strm.avail_out = static_cast<uInt>(comp_buf.size());

                int ret = deflate(&strm, Z_FINISH);
                size_t comp_size = strm.total_out;
                deflateEnd(&strm);

                if (ret != Z_STREAM_END) {
                    throw LayerfileError("zlib compression failed for '" + internal_path + "'.");
                }

                uint32_t local_offset = static_cast<uint32_t>(out_.tellp());

                write_le32(out_, 0x04034b50);
                write_le16(out_, 20);
                write_le16(out_, 0);
                write_le16(out_, 8);
                write_le16(out_, 0);
                write_le16(out_, 0);
                write_le32(out_, static_cast<uint32_t>(file_crc));
                write_le32(out_, static_cast<uint32_t>(comp_size));
                write_le32(out_, static_cast<uint32_t>(content.size()));
                write_le16(out_, static_cast<uint16_t>(internal_path.size()));
                write_le16(out_, 0);
                out_.write(internal_path.data(), internal_path.size());
                if (comp_size > 0) {
                    out_.write(reinterpret_cast<const char*>(comp_buf.data()), comp_size);
                }

                if (!out_.good()) {
                    throw LayerfileError("Failed to write '" + internal_path + "' to archive.");
                }

                WrittenEntry e;
                e.name        = internal_path;
                e.crc         = static_cast<uint32_t>(file_crc);
                e.comp_size   = static_cast<uint32_t>(comp_size);
                e.uncomp_size = static_cast<uint32_t>(content.size());
                e.offset      = local_offset;
                entries_.push_back(e);
            }

            void finalize() {
                if (finalized_) return;

                uint32_t cd_offset = static_cast<uint32_t>(out_.tellp());

                for (size_t i = 0; i < entries_.size(); ++i) {
                    const WrittenEntry& e = entries_[i];
                    write_le32(out_, 0x02014b50);
                    write_le16(out_, 20);
                    write_le16(out_, 20);
                    write_le16(out_, 0);
                    write_le16(out_, 8);
                    write_le16(out_, 0);
                    write_le16(out_, 0);
                    write_le32(out_, e.crc);
                    write_le32(out_, e.comp_size);
                    write_le32(out_, e.uncomp_size);
                    write_le16(out_, static_cast<uint16_t>(e.name.size()));
                    write_le16(out_, 0);
                    write_le16(out_, 0);
                    write_le16(out_, 0);
                    write_le16(out_, 0);
                    write_le32(out_, 0);
                    write_le32(out_, e.offset);
                    out_.write(e.name.data(), e.name.size());
                }

                uint32_t cd_size = static_cast<uint32_t>(out_.tellp()) - cd_offset;

                write_le32(out_, 0x06054b50);
                write_le16(out_, 0);
                write_le16(out_, 0);
                write_le16(out_, static_cast<uint16_t>(entries_.size()));
                write_le16(out_, static_cast<uint16_t>(entries_.size()));
                write_le32(out_, cd_size);
                write_le32(out_, cd_offset);
                write_le16(out_, 0);

                out_.flush();
                if (!out_.good()) {
                    throw LayerfileError("Failed to finalize ZIP archive.");
                }
                finalized_ = true;
            }
        };

        #endif // _WIN32
    } // anonymous namespace

    // =====================================================================
    // PointColumn Implementation
    // =====================================================================
    PointColumn::PointColumn() : type(ColumnType::Float64) {}

    PointColumn::PointColumn(const std::string& col_name, ColumnType col_type)
    : name(col_name), type(col_type) {}

    size_t PointColumn::size() const {
        switch (type) {
            case ColumnType::Float64: return f64_values.size();
            case ColumnType::Int64:   return i64_values.size();
            case ColumnType::UInt8:   return u8_values.size();
            case ColumnType::String:
            case ColumnType::Json:    return str_values.size();
        }
        return 0;
    }

    bool PointColumn::is_valid(size_t row_idx) const {
        if (validity_mask.empty()) return true;
        size_t byte_idx = row_idx >> 3;
        if (byte_idx >= validity_mask.size()) return false;
        return (validity_mask[byte_idx] & (1u << (row_idx & 7))) != 0;
    }

    // =====================================================================
    // Data Model 1: Stake Implementation
    // =====================================================================
    Stake::Stake()
    : latitude(0.0), longitude(0.0), elevation(0.0),
    timestamp(current_epoch()), metadata(Json::objectValue) {}

    Stake::Stake(double lat, double lon, double elev, const std::string& type,
                 const std::string& stake_name, const std::string& stake_notes,
                 const Json::Value& meta, int64_t ts)
    : latitude(lat), longitude(lon), elevation(elev), stake_type(type),
    timestamp(ts < 0 ? current_epoch() : ts), name(stake_name),
    notes(stake_notes), metadata(meta.isNull() ? Json::Value(Json::objectValue) : meta) {
        validate();
    }

    void Stake::validate() const {
        if (stake_type != "hub" && stake_type != "reference") {
            throw StakeValidationError("Invalid stake_type '" + stake_type + "'. Must be 'hub' or 'reference'.");
        }
        if (latitude < -90.0 || latitude > 90.0) {
            throw StakeValidationError("Latitude out of bounds (-90.0 to 90.0).");
        }
        if (longitude < -180.0 || longitude > 180.0) {
            throw StakeValidationError("Longitude out of bounds (-180.0 to 180.0).");
        }
        if (timestamp < 0) {
            throw StakeValidationError("Timestamp must be a positive Unix Epoch integer.");
        }
        if (!metadata.isObject()) {
            throw StakeValidationError("Stake metadata must be a JSON object (key:value dictionary).");
        }
    }

    Json::Value Stake::to_json() const {
        validate();
        Json::Value j(Json::objectValue);
        j["latitude"] = latitude;
        j["longitude"] = longitude;
        j["elevation"] = elevation;
        j["stake_type"] = stake_type;
        j["timestamp"] = static_cast<Json::Int64>(timestamp);
        j["name"] = name.empty() ? Json::Value(Json::nullValue) : Json::Value(name);
        j["notes"] = notes.empty() ? Json::Value(Json::nullValue) : Json::Value(notes);
        j["metadata"] = metadata;
        return j;
    }

    Stake Stake::from_json(const Json::Value& j) {
        if (!j.isObject()) {
            throw StakeValidationError("Stake JSON root must be an object.");
        }
        std::vector<std::string> req = {"latitude", "longitude", "elevation", "stake_type", "timestamp"};
        for (size_t i = 0; i < req.size(); ++i) {
            if (!j.isMember(req[i]) || j[req[i]].isNull()) {
                throw StakeValidationError("Stake missing required field: " + req[i]);
            }
        }
        if (!j["latitude"].isNumeric() || !j["longitude"].isNumeric() || !j["elevation"].isNumeric()) {
            throw StakeValidationError("Latitude, longitude, and elevation must be numeric.");
        }
        if (!j["stake_type"].isString() || !j["timestamp"].isIntegral()) {
            throw StakeValidationError("Invalid type for stake_type or timestamp.");
        }

        Stake s;
        s.latitude = j["latitude"].asDouble();
        s.longitude = j["longitude"].asDouble();
        s.elevation = j["elevation"].asDouble();
        s.stake_type = j["stake_type"].asString();
        s.timestamp = j["timestamp"].asInt64();
        if (j.isMember("name") && j["name"].isString()) s.name = j["name"].asString();
        if (j.isMember("notes") && j["notes"].isString()) s.notes = j["notes"].asString();
        if (j.isMember("metadata") && !j["metadata"].isNull()) {
            s.metadata = j["metadata"];
        } else {
            s.metadata = Json::Value(Json::objectValue);
        }

        s.validate();
        return s;
    }

    // =====================================================================
    // Data Model 2: Feature & Layer Implementation
    // =====================================================================
    Feature::Feature()
    : feature_type("line"), data(Json::objectValue), columns_authoritative_(false) {}

    Feature::Feature(const std::string& cat, const std::string& type)
    : category(cat), feature_type(type), data(Json::objectValue), columns_authoritative_(false) {}

    void Feature::validate_point(const Json::Value& pt, size_t idx) {
        if (!pt.isObject()) {
            throw LayerValidationError("Point at index " + std::to_string(idx) + " must be a key:value object.");
        }
        if (!pt.isMember("latitude") || !pt.isMember("longitude")) {
            throw LayerValidationError("Point at index " + std::to_string(idx) + " missing 'latitude' or 'longitude'.");
        }
        if (!pt["latitude"].isNumeric() || !pt["longitude"].isNumeric()) {
            throw LayerValidationError("Point at index " + std::to_string(idx) + " has non-numeric coordinates.");
        }
        double lat = pt["latitude"].asDouble();
        double lon = pt["longitude"].asDouble();
        if (lat < -90.0 || lat > 90.0 || lon < -180.0 || lon > 180.0) {
            throw LayerValidationError("Point at index " + std::to_string(idx) + " coordinates out of bounds.");
        }
    }

    void Feature::add_point(double latitude, double longitude, const Json::Value& extra_attributes) {
        if (!extra_attributes.isObject()) {
            throw LayerValidationError("Extra point attributes must be a key:value JSON object.");
        }
        if (columns_authoritative_) {
            sync_points_from_columns();
            columns_authoritative_ = false;
        }
        Json::Value pt = extra_attributes;
        pt["latitude"] = latitude;
        pt["longitude"] = longitude;
        validate_point(pt, points.size());
        points.push_back(pt);
        columns_.clear();
    }

    size_t Feature::point_count() const {
        if (columns_authoritative_) {
            return columns_.empty() ? 0 : columns_[0].size();
        }
        return points.size();
    }

    bool Feature::has_columnar_data() const {
        return columns_authoritative_ || !columns_.empty();
    }

    void Feature::set_coordinates_columnar(const std::vector<double>& latitudes,
                                           const std::vector<double>& longitudes) {
        if (latitudes.size() != longitudes.size()) {
            throw LayerValidationError("Latitude and longitude vectors must have the exact same size.");
        }
        for (size_t i = 0; i < latitudes.size(); ++i) {
            if (latitudes[i] < -90.0 || latitudes[i] > 90.0 ||
                longitudes[i] < -180.0 || longitudes[i] > 180.0) {
                throw LayerValidationError("Coordinate out of bounds at index " + std::to_string(i) + ".");
                }
        }

        columns_.clear();
        PointColumn lat_col("latitude", ColumnType::Float64);
        lat_col.f64_values = latitudes;
        PointColumn lon_col("longitude", ColumnType::Float64);
        lon_col.f64_values = longitudes;

        columns_.push_back(lat_col);
        columns_.push_back(lon_col);

        points.clear();
        columns_authoritative_ = true;
                                           }

                                           void Feature::set_float64_column(const std::string& attr_name, const std::vector<double>& values) {
                                               if (!columns_authoritative_) {
                                                   sync_columns_from_points();
                                                   columns_authoritative_ = true;
                                                   points.clear();
                                               }
                                               if (columns_.size() < 2) {
                                                   throw LayerValidationError("Call set_coordinates_columnar() before adding extra attribute columns.");
                                               }
                                               if (values.size() != columns_[0].size()) {
                                                   throw LayerValidationError("Column '" + attr_name + "' size does not match point count.");
                                               }

                                               for (size_t i = 0; i < columns_.size(); ++i) {
                                                   if (columns_[i].name == attr_name) {
                                                       columns_[i] = PointColumn(attr_name, ColumnType::Float64);
                                                       columns_[i].f64_values = values;
                                                       return;
                                                   }
                                               }
                                               PointColumn col(attr_name, ColumnType::Float64);
                                               col.f64_values = values;
                                               columns_.push_back(col);
                                           }

                                           void Feature::set_int64_column(const std::string& attr_name, const std::vector<int64_t>& values) {
                                               if (!columns_authoritative_) {
                                                   sync_columns_from_points();
                                                   columns_authoritative_ = true;
                                                   points.clear();
                                               }
                                               if (columns_.size() < 2) {
                                                   throw LayerValidationError("Call set_coordinates_columnar() before adding extra attribute columns.");
                                               }
                                               if (values.size() != columns_[0].size()) {
                                                   throw LayerValidationError("Column '" + attr_name + "' size does not match point count.");
                                               }

                                               for (size_t i = 0; i < columns_.size(); ++i) {
                                                   if (columns_[i].name == attr_name) {
                                                       columns_[i] = PointColumn(attr_name, ColumnType::Int64);
                                                       columns_[i].i64_values = values;
                                                       return;
                                                   }
                                               }
                                               PointColumn col(attr_name, ColumnType::Int64);
                                               col.i64_values = values;
                                               columns_.push_back(col);
                                           }

                                           void Feature::set_uint8_column(const std::string& attr_name, const std::vector<uint8_t>& values) {
                                               if (!columns_authoritative_) {
                                                   sync_columns_from_points();
                                                   columns_authoritative_ = true;
                                                   points.clear();
                                               }
                                               if (columns_.size() < 2) {
                                                   throw LayerValidationError("Call set_coordinates_columnar() before adding extra attribute columns.");
                                               }
                                               if (values.size() != columns_[0].size()) {
                                                   throw LayerValidationError("Column '" + attr_name + "' size does not match point count.");
                                               }

                                               for (size_t i = 0; i < columns_.size(); ++i) {
                                                   if (columns_[i].name == attr_name) {
                                                       columns_[i] = PointColumn(attr_name, ColumnType::UInt8);
                                                       columns_[i].u8_values = values;
                                                       return;
                                                   }
                                               }
                                               PointColumn col(attr_name, ColumnType::UInt8);
                                               col.u8_values = values;
                                               columns_.push_back(col);
                                           }

                                           void Feature::set_string_column(const std::string& attr_name, const std::vector<std::string>& values) {
                                               if (!columns_authoritative_) {
                                                   sync_columns_from_points();
                                                   columns_authoritative_ = true;
                                                   points.clear();
                                               }
                                               if (columns_.size() < 2) {
                                                   throw LayerValidationError("Call set_coordinates_columnar() before adding extra attribute columns.");
                                               }
                                               if (values.size() != columns_[0].size()) {
                                                   throw LayerValidationError("Column '" + attr_name + "' size does not match point count.");
                                               }

                                               for (size_t i = 0; i < columns_.size(); ++i) {
                                                   if (columns_[i].name == attr_name) {
                                                       columns_[i] = PointColumn(attr_name, ColumnType::String);
                                                       columns_[i].str_values = values;
                                                       return;
                                                   }
                                               }
                                               PointColumn col(attr_name, ColumnType::String);
                                               col.str_values = values;
                                               columns_.push_back(col);
                                           }

                                           void Feature::convert_to_binary() {
                                               if (!columns_authoritative_) {
                                                   sync_columns_from_points();
                                                   columns_authoritative_ = true;
                                                   points.clear();
                                               }
                                           }

                                           void Feature::convert_to_json() {
                                               if (columns_authoritative_) {
                                                   sync_points_from_columns();
                                                   columns_authoritative_ = false;
                                                   columns_.clear();
                                               }
                                           }

                                           const std::vector<PointColumn>& Feature::get_columns() const {
                                               if (!columns_authoritative_ && columns_.empty() && !points.empty()) {
                                                   sync_columns_from_points();
                                               }
                                               return columns_;
                                           }

                                           const PointColumn& Feature::get_column(const std::string& attr_name) const {
                                               const std::vector<PointColumn>& cols = get_columns();
                                               for (size_t i = 0; i < cols.size(); ++i) {
                                                   if (cols[i].name == attr_name) {
                                                       return cols[i];
                                                   }
                                               }
                                               throw std::out_of_range("No point column named '" + attr_name + "'.");
                                           }

                                           const std::vector<Json::Value>& Feature::materialize_points() {
                                               if (columns_authoritative_ && points.empty() && !columns_.empty()) {
                                                   sync_points_from_columns();
                                               }
                                               return points;
                                           }

                                           void Feature::sync_columns_from_points() const {
                                               columns_.clear();
                                               const size_t n = points.size();
                                               if (n == 0) return;

                                               std::vector<std::string> keys = {"latitude", "longitude"};
                                               std::set<std::string> seen = {"latitude", "longitude"};

                                               for (size_t i = 0; i < n; ++i) {
                                                   validate_point(points[i], i);
                                                   std::vector<std::string> mbrs = points[i].getMemberNames();
                                                   for (size_t m = 0; m < mbrs.size(); ++m) {
                                                       if (!seen.count(mbrs[m])) {
                                                           seen.insert(mbrs[m]);
                                                           keys.push_back(mbrs[m]);
                                                       }
                                                   }
                                               }

                                               for (size_t k_idx = 0; k_idx < keys.size(); ++k_idx) {
                                                   const std::string& key = keys[k_idx];
                                                   if (key == "latitude" || key == "longitude") {
                                                       PointColumn col(key, ColumnType::Float64);
                                                       col.f64_values.resize(n);
                                                       for (size_t i = 0; i < n; ++i) {
                                                           col.f64_values[i] = points[i][key].asDouble();
                                                       }
                                                       columns_.push_back(col);
                                                       continue;
                                                   }

                                                   bool has_missing = false;
                                                   bool all_bool = true;
                                                   bool all_int = true;
                                                   bool all_num = true;
                                                   bool all_str = true;
                                                   bool non_null_found = false;

                                                   for (size_t i = 0; i < n; ++i) {
                                                       if (!points[i].isMember(key) || points[i][key].isNull()) {
                                                           has_missing = true;
                                                           continue;
                                                       }
                                                       non_null_found = true;
                                                       const Json::Value& v = points[i][key];
                                                       if (v.isBool()) {
                                                           all_int = false;
                                                           all_num = false;
                                                           all_str = false;
                                                       } else if (v.isInt64() || v.isInt() || v.isUInt()) {
                                                           all_bool = false;
                                                           all_str = false;
                                                       } else if (v.isNumeric()) {
                                                           all_bool = false;
                                                           all_int = false;
                                                           all_str = false;
                                                       } else if (v.isString()) {
                                                           all_bool = false;
                                                           all_int = false;
                                                           all_num = false;
                                                       } else {
                                                           all_bool = all_int = all_num = all_str = false;
                                                           break;
                                                       }
                                                   }

                                                   std::vector<uint8_t> mask;
                                                   if (has_missing) {
                                                       mask.assign((n + 7) / 8, 0);
                                                       for (size_t i = 0; i < n; ++i) {
                                                           if (points[i].isMember(key) && !points[i][key].isNull()) {
                                                               mask[i >> 3] |= static_cast<uint8_t>(1u << (i & 7));
                                                           }
                                                       }
                                                   }

                                                   if (!non_null_found || all_num) {
                                                       if (non_null_found && all_int) {
                                                           PointColumn col(key, ColumnType::Int64);
                                                           col.validity_mask = mask;
                                                           col.i64_values.resize(n, 0);
                                                           for (size_t i = 0; i < n; ++i) {
                                                               if (points[i].isMember(key) && !points[i][key].isNull()) {
                                                                   col.i64_values[i] = points[i][key].asInt64();
                                                               }
                                                           }
                                                           columns_.push_back(col);
                                                       } else {
                                                           PointColumn col(key, ColumnType::Float64);
                                                           col.validity_mask = mask;
                                                           col.f64_values.resize(n, 0.0);
                                                           for (size_t i = 0; i < n; ++i) {
                                                               if (points[i].isMember(key) && !points[i][key].isNull()) {
                                                                   col.f64_values[i] = points[i][key].asDouble();
                                                               }
                                                           }
                                                           columns_.push_back(col);
                                                       }
                                                   } else if (all_bool) {
                                                       PointColumn col(key, ColumnType::UInt8);
                                                       col.validity_mask = mask;
                                                       col.u8_values.resize(n, 0);
                                                       for (size_t i = 0; i < n; ++i) {
                                                           if (points[i].isMember(key) && !points[i][key].isNull()) {
                                                               col.u8_values[i] = points[i][key].asBool() ? 1 : 0;
                                                           }
                                                       }
                                                       columns_.push_back(col);
                                                   } else if (all_str) {
                                                       PointColumn col(key, ColumnType::String);
                                                       col.validity_mask = mask;
                                                       col.str_values.resize(n);
                                                       for (size_t i = 0; i < n; ++i) {
                                                           if (points[i].isMember(key) && !points[i][key].isNull()) {
                                                               col.str_values[i] = points[i][key].asString();
                                                           }
                                                       }
                                                       columns_.push_back(col);
                                                   } else {
                                                       PointColumn col(key, ColumnType::Json);
                                                       col.validity_mask = mask;
                                                       col.str_values.resize(n);
                                                       for (size_t i = 0; i < n; ++i) {
                                                           if (points[i].isMember(key) && !points[i][key].isNull()) {
                                                               col.str_values[i] = serialize_json_compact(points[i][key]);
                                                           } else {
                                                               col.str_values[i] = "null";
                                                           }
                                                       }
                                                       columns_.push_back(col);
                                                   }
                                               }
                                           }

                                           void Feature::sync_points_from_columns() {
                                               points.clear();
                                               if (columns_.empty()) return;
                                               const size_t n = columns_[0].size();
                                               points.resize(n, Json::Value(Json::objectValue));

                                               for (size_t c = 0; c < columns_.size(); ++c) {
                                                   const PointColumn& col = columns_[c];
                                                   for (size_t i = 0; i < n; ++i) {
                                                       if (!col.is_valid(i)) continue;
                                                       switch (col.type) {
                                                           case ColumnType::Float64:
                                                               points[i][col.name] = col.f64_values[i];
                                                               break;
                                                           case ColumnType::Int64:
                                                               points[i][col.name] = static_cast<Json::Int64>(col.i64_values[i]);
                                                               break;
                                                           case ColumnType::UInt8:
                                                               points[i][col.name] = (col.u8_values[i] != 0);
                                                               break;
                                                           case ColumnType::String:
                                                               points[i][col.name] = col.str_values[i];
                                                               break;
                                                           case ColumnType::Json:
                                                               points[i][col.name] = parse_json_string(col.str_values[i], col.name);
                                                               break;
                                                       }
                                                   }
                                               }
                                           }

                                           void Feature::validate() const {
                                               if (category != "sub-surface" && category != "surface" && category != "supra-surface") {
                                                   throw LayerValidationError("Invalid feature category '" + category + "'.");
                                               }
                                               if (feature_type.empty()) {
                                                   throw LayerValidationError("feature_type cannot be empty.");
                                               }
                                               if (feature_type == "line" && point_count() == 0) {
                                                   throw LayerValidationError("A 'line' feature must contain at least one point.");
                                               }
                                               if (!data.isObject()) {
                                                   throw LayerValidationError("Feature 'data' must be a JSON object.");
                                               }

                                               if (columns_authoritative_ && points.empty()) {
                                                   if (!columns_.empty()) {
                                                       bool has_lat = false;
                                                       bool has_lon = false;
                                                       size_t n = columns_[0].size();
                                                       for (size_t c = 0; c < columns_.size(); ++c) {
                                                           if (columns_[c].size() != n) {
                                                               throw LayerValidationError("Column '" + columns_[c].name + "' length mismatch.");
                                                           }
                                                           if (columns_[c].name == "latitude" && columns_[c].type == ColumnType::Float64) {
                                                               has_lat = true;
                                                               for (size_t i = 0; i < n; ++i) {
                                                                   if (columns_[c].f64_values[i] < -90.0 || columns_[c].f64_values[i] > 90.0) {
                                                                       throw LayerValidationError("Latitude out of bounds in columnar feature.");
                                                                   }
                                                               }
                                                           }
                                                           if (columns_[c].name == "longitude" && columns_[c].type == ColumnType::Float64) {
                                                               has_lon = true;
                                                               for (size_t i = 0; i < n; ++i) {
                                                                   if (columns_[c].f64_values[i] < -180.0 || columns_[c].f64_values[i] > 180.0) {
                                                                       throw LayerValidationError("Longitude out of bounds in columnar feature.");
                                                                   }
                                                               }
                                                           }
                                                       }
                                                       if (!has_lat || !has_lon) {
                                                           throw LayerValidationError("Columnar feature missing 'latitude' or 'longitude'.");
                                                       }
                                                   }
                                               } else {
                                                   for (size_t i = 0; i < points.size(); ++i) {
                                                       validate_point(points[i], i);
                                                   }
                                               }
                                           }

                                           Json::Value Feature::to_json() const {
                                               validate();
                                               Json::Value j(Json::objectValue);
                                               j["category"] = category;
                                               j["feature_type"] = feature_type;

                                               Json::Value pts_arr(Json::arrayValue);
                                               if (columns_authoritative_ && points.empty() && !columns_.empty()) {
                                                   const size_t n = columns_[0].size();
                                                   for (size_t i = 0; i < n; ++i) {
                                                       Json::Value pt(Json::objectValue);
                                                       for (size_t c = 0; c < columns_.size(); ++c) {
                                                           const PointColumn& col = columns_[c];
                                                           if (!col.is_valid(i)) continue;
                                                           switch (col.type) {
                                                               case ColumnType::Float64: pt[col.name] = col.f64_values[i]; break;
                                                               case ColumnType::Int64:   pt[col.name] = static_cast<Json::Int64>(col.i64_values[i]); break;
                                                               case ColumnType::UInt8:   pt[col.name] = (col.u8_values[i] != 0); break;
                                                               case ColumnType::String:  pt[col.name] = col.str_values[i]; break;
                                                               case ColumnType::Json:    pt[col.name] = parse_json_string(col.str_values[i], col.name); break;
                                                           }
                                                       }
                                                       pts_arr.append(pt);
                                                   }
                                               } else {
                                                   for (size_t i = 0; i < points.size(); ++i) {
                                                       pts_arr.append(points[i]);
                                                   }
                                               }

                                               j["points"] = pts_arr;
                                               j["data"] = data;
                                               return j;
                                           }

                                           Json::Value Feature::to_binary_json(std::string& binary_stream_append) const {
                                               validate();
                                               if (!columns_authoritative_ || !points.empty()) {
                                                   sync_columns_from_points();
                                               }

                                               const size_t start_offset = binary_stream_append.size();
                                               const size_t cnt = columns_.empty() ? 0 : columns_[0].size();

                                               Json::Value col_specs(Json::arrayValue);
                                               for (size_t c = 0; c < columns_.size(); ++c) {
                                                   const PointColumn& col = columns_[c];
                                                   Json::Value spec(Json::objectValue);
                                                   spec["name"] = col.name;
                                                   spec["type"] = column_type_to_string(col.type);
                                                   col_specs.append(spec);

                                                   if (cnt == 0) continue;

                                                   if (!col.validity_mask.empty()) {
                                                       binary_stream_append.push_back('\x01');
                                                       binary_stream_append.append(reinterpret_cast<const char*>(col.validity_mask.data()),
                                                                                   col.validity_mask.size());
                                                   } else {
                                                       binary_stream_append.push_back('\x00');
                                                   }

                                                   switch (col.type) {
                                                       case ColumnType::Float64:
                                                           append_64bit_array_le(binary_stream_append, col.f64_values.data(), cnt);
                                                           break;
                                                       case ColumnType::Int64:
                                                           append_64bit_array_le(binary_stream_append, col.i64_values.data(), cnt);
                                                           break;
                                                       case ColumnType::UInt8:
                                                           binary_stream_append.append(reinterpret_cast<const char*>(col.u8_values.data()), cnt);
                                                           break;
                                                       case ColumnType::String:
                                                       case ColumnType::Json:
                                                           for (size_t i = 0; i < cnt; ++i) {
                                                               const std::string& s = col.str_values[i];
                                                               append_u32_le(binary_stream_append, static_cast<uint32_t>(s.size()));
                                                               binary_stream_append.append(s.data(), s.size());
                                                           }
                                                           break;
                                                   }
                                               }

                                               const size_t byte_length = binary_stream_append.size() - start_offset;

                                               Json::Value bp(Json::objectValue);
                                               bp["offset"] = static_cast<Json::UInt64>(start_offset);
                                               bp["count"] = static_cast<Json::UInt64>(cnt);
                                               bp["byte_length"] = static_cast<Json::UInt64>(byte_length);
                                               bp["columns"] = col_specs;

                                               Json::Value j(Json::objectValue);
                                               j["category"] = category;
                                               j["feature_type"] = feature_type;
                                               j["binary_points"] = bp;
                                               j["data"] = data;
                                               return j;
                                           }

                                           Feature Feature::from_json(const Json::Value& j, const uint8_t* bin_data, size_t bin_size) {
                                               if (!j.isObject() || !j.isMember("category") || !j.isMember("feature_type")) {
                                                   throw LayerValidationError("Feature JSON missing 'category' or 'feature_type'.");
                                               }
                                               Feature f(j["category"].asString(), j["feature_type"].asString());
                                               if (j.isMember("data") && !j["data"].isNull()) {
                                                   f.data = j["data"];
                                               }

                                               if (j.isMember("binary_points") && !j["binary_points"].isNull()) {
                                                   if (!bin_data || bin_size < 12) {
                                                       throw LayerfileError("Feature specifies 'binary_points', but companion binary data is missing.");
                                                   }
                                                   const Json::Value& bp = j["binary_points"];
                                                   size_t pos = static_cast<size_t>(bp["offset"].asUInt64());
                                                   size_t count = static_cast<size_t>(bp["count"].asUInt64());
                                                   const Json::Value& col_specs = bp["columns"];
                                                   const size_t mask_len = (count + 7) / 8;

                                                   if (count > 0) {
                                                       for (Json::ArrayIndex c = 0; c < col_specs.size(); ++c) {
                                                           std::string col_name = col_specs[c]["name"].asString();
                                                           ColumnType col_type = column_type_from_string(col_specs[c]["type"].asString());

                                                           if (pos + 1 > bin_size) {
                                                               throw LayerfileError("Truncated binary points buffer at column header.");
                                                           }
                                                           uint8_t has_mask = bin_data[pos++];

                                                           PointColumn col(col_name, col_type);
                                                           if (has_mask) {
                                                               if (pos + mask_len > bin_size) {
                                                                   throw LayerfileError("Truncated binary points buffer at validity mask.");
                                                               }
                                                               col.validity_mask.assign(bin_data + pos, bin_data + pos + mask_len);
                                                               pos += mask_len;
                                                           }

                                                           if (col_type == ColumnType::Float64) {
                                                               size_t byte_len = count * 8;
                                                               if (pos + byte_len > bin_size) {
                                                                   throw LayerfileError("Truncated float64 column '" + col_name + "'.");
                                                               }
                                                               col.f64_values.resize(count);
                                                               read_64bit_array_le(bin_data + pos, col.f64_values.data(), count);
                                                               pos += byte_len;
                                                           } else if (col_type == ColumnType::Int64) {
                                                               size_t byte_len = count * 8;
                                                               if (pos + byte_len > bin_size) {
                                                                   throw LayerfileError("Truncated int64 column '" + col_name + "'.");
                                                               }
                                                               col.i64_values.resize(count);
                                                               read_64bit_array_le(bin_data + pos, col.i64_values.data(), count);
                                                               pos += byte_len;
                                                           } else if (col_type == ColumnType::UInt8) {
                                                               size_t byte_len = count;
                                                               if (pos + byte_len > bin_size) {
                                                                   throw LayerfileError("Truncated uint8 column '" + col_name + "'.");
                                                               }
                                                               col.u8_values.assign(bin_data + pos, bin_data + pos + byte_len);
                                                               pos += byte_len;
                                                           } else if (col_type == ColumnType::String || col_type == ColumnType::Json) {
                                                               col.str_values.resize(count);
                                                               for (size_t i = 0; i < count; ++i) {
                                                                   if (pos + 4 > bin_size) {
                                                                       throw LayerfileError("Truncated string length prefix in column '" + col_name + "'.");
                                                                   }
                                                                   uint32_t slen = read_u32_le(bin_data + pos);
                                                                   pos += 4;
                                                                   if (pos + slen > bin_size) {
                                                                       throw LayerfileError("Truncated string payload in column '" + col_name + "'.");
                                                                   }
                                                                   col.str_values[i].assign(reinterpret_cast<const char*>(bin_data + pos), slen);
                                                                   pos += slen;
                                                               }
                                                           }
                                                           f.columns_.push_back(col);
                                                       }

                                                       bool has_lat = false, has_lon = false;
                                                       for (size_t c = 0; c < f.columns_.size(); ++c) {
                                                           if (f.columns_[c].name == "latitude") {
                                                               has_lat = true;
                                                               for (size_t i = 0; i < f.columns_[c].f64_values.size(); ++i) {
                                                                   double lat = f.columns_[c].f64_values[i];
                                                                   if (lat < -90.0 || lat > 90.0) throw LayerValidationError("Binary latitude out of bounds.");
                                                               }
                                                           } else if (f.columns_[c].name == "longitude") {
                                                               has_lon = true;
                                                               for (size_t i = 0; i < f.columns_[c].f64_values.size(); ++i) {
                                                                   double lon = f.columns_[c].f64_values[i];
                                                                   if (lon < -180.0 || lon > 180.0) throw LayerValidationError("Binary longitude out of bounds.");
                                                               }
                                                           }
                                                       }
                                                       if (!has_lat || !has_lon) {
                                                           throw LayerValidationError("Binary point block missing 'latitude' or 'longitude'.");
                                                       }
                                                       f.columns_authoritative_ = true;
                                                       f.points.clear();
                                                   }
                                                   return f;
                                               }

                                               if (j.isMember("points")) {
                                                   if (!j["points"].isArray()) {
                                                       throw LayerValidationError("Feature 'points' must be an array.");
                                                   }
                                                   for (Json::ArrayIndex i = 0; i < j["points"].size(); ++i) {
                                                       f.points.push_back(j["points"][i]);
                                                   }
                                               }
                                               f.validate();
                                               return f;
                                           }

                                           Layer::Layer() : timestamp(current_epoch()), metadata(Json::objectValue), use_binary_points(false) {}

                                           Layer::Layer(const std::string& stake, const std::string& layer_name, bool binary_points)
                                           : stake_id(stake), name(layer_name), timestamp(current_epoch()),
                                           metadata(Json::objectValue), use_binary_points(binary_points) {
                                               validate();
                                           }

                                           void Layer::add_feature(const std::string& feature_id, const Feature& feat, WarningHandler warn_cb) {
                                               feat.validate();
                                               features[feature_id] = feat;
                                               timestamp = current_epoch();
                                               check_category_composition(warn_cb);
                                           }

                                           void Layer::convert_to_binary() {
                                               for (std::map<std::string, Feature>::iterator it = features.begin(); it != features.end(); ++it) {
                                                   it->second.convert_to_binary();
                                               }
                                               use_binary_points = true;
                                               timestamp = current_epoch();
                                           }

                                           void Layer::convert_to_json() {
                                               for (std::map<std::string, Feature>::iterator it = features.begin(); it != features.end(); ++it) {
                                                   it->second.convert_to_json();
                                               }
                                               use_binary_points = false;
                                               timestamp = current_epoch();
                                           }

                                           void Layer::check_category_composition(WarningHandler warn_cb) const {
                                               if (!warn_cb) return;
                                               std::set<std::string> cats;
                                               for (std::map<std::string, Feature>::const_iterator it = features.begin(); it != features.end(); ++it) {
                                                   cats.insert(it->second.category);
                                               }
                                               std::string label = name.empty() ? "Unnamed" : name;
                                               if (cats.count("sub-surface") && !cats.count("surface")) {
                                                   warn_cb("Layer '" + label + "' contains a 'sub-surface' feature but no 'surface' feature.");
                                               }
                                               if (cats.count("supra-surface") && !cats.count("surface")) {
                                                   warn_cb("Layer '" + label + "' contains a 'supra-surface' feature but no 'surface' feature.");
                                               }
                                           }

                                           void Layer::validate() const {
                                               if (stake_id.empty()) {
                                                   throw LayerValidationError("Layer must have a non-empty 'stake_id'.");
                                               }
                                               if (!metadata.isObject()) {
                                                   throw LayerValidationError("Layer metadata must be a JSON object.");
                                               }
                                               for (std::map<std::string, Feature>::const_iterator it = features.begin(); it != features.end(); ++it) {
                                                   it->second.validate();
                                               }
                                           }

                                           Json::Value Layer::to_json(WarningHandler warn_cb) const {
                                               validate();
                                               check_category_composition(warn_cb);

                                               Json::Value feat_json(Json::objectValue);
                                               for (std::map<std::string, Feature>::const_iterator it = features.begin(); it != features.end(); ++it) {
                                                   feat_json[it->first] = it->second.to_json();
                                               }

                                               Json::Value j(Json::objectValue);
                                               j["stake_id"] = stake_id;
                                               j["name"] = name.empty() ? Json::Value(Json::nullValue) : Json::Value(name);
                                               j["timestamp"] = static_cast<Json::Int64>(timestamp);
                                               j["metadata"] = metadata;
                                               j["features"] = feat_json;
                                               return j;
                                           }

                                           Json::Value Layer::to_json_and_binary(const std::string& binary_internal_path,
                                                                                 std::string& out_binary_blob,
                                                                                 WarningHandler warn_cb) const {
                                                                                     validate();
                                                                                     check_category_composition(warn_cb);

                                                                                     out_binary_blob.clear();
                                                                                     out_binary_blob.append("LYRB", 4);
                                                                                     append_u32_le(out_binary_blob, kBinFormatVersion);
                                                                                     append_u32_le(out_binary_blob, static_cast<uint32_t>(features.size()));

                                                                                     Json::Value feat_json(Json::objectValue);
                                                                                     for (std::map<std::string, Feature>::const_iterator it = features.begin(); it != features.end(); ++it) {
                                                                                         feat_json[it->first] = it->second.to_binary_json(out_binary_blob);
                                                                                     }

                                                                                     Json::Value j(Json::objectValue);
                                                                                     j["stake_id"] = stake_id;
                                                                                     j["name"] = name.empty() ? Json::Value(Json::nullValue) : Json::Value(name);
                                                                                     j["timestamp"] = static_cast<Json::Int64>(timestamp);
                                                                                     j["points_binary_file"] = binary_internal_path;
                                                                                     j["metadata"] = metadata;
                                                                                     j["features"] = feat_json;
                                                                                     return j;
                                                                                 }

                                                                                 Layer Layer::from_json(const Json::Value& j, const std::string* binary_blob) {
                                                                                     if (!j.isObject() || !j.isMember("stake_id") || !j["stake_id"].isString()) {
                                                                                         throw LayerValidationError("Layer JSON is missing required string 'stake_id'.");
                                                                                     }
                                                                                     Layer l;
                                                                                     l.stake_id = j["stake_id"].asString();
                                                                                     if (j.isMember("name") && j["name"].isString()) l.name = j["name"].asString();
                                                                                     if (j.isMember("timestamp") && j["timestamp"].isIntegral()) l.timestamp = j["timestamp"].asInt64();
                                                                                     if (j.isMember("metadata") && !j["metadata"].isNull()) {
                                                                                         l.metadata = j["metadata"];
                                                                                     }

                                                                                     bool uses_bin = j.isMember("points_binary_file") && !j["points_binary_file"].isNull();
                                                                                     const uint8_t* bin_ptr = nullptr;
                                                                                     size_t bin_sz = 0;

                                                                                     if (uses_bin) {
                                                                                         if (!binary_blob || binary_blob->size() < 12) {
                                                                                             throw LayerfileError("Binary points file missing or corrupted (< 12 bytes).");
                                                                                         }
                                                                                         if (std::memcmp(binary_blob->data(), "LYRB", 4) != 0) {
                                                                                             throw LayerfileError("Invalid binary points file magic header (expected 'LYRB').");
                                                                                         }
                                                                                         bin_ptr = reinterpret_cast<const uint8_t*>(binary_blob->data());
                                                                                         bin_sz = binary_blob->size();
                                                                                         l.use_binary_points = true;
                                                                                     }

                                                                                     if (j.isMember("features")) {
                                                                                         if (!j["features"].isObject()) {
                                                                                             throw LayerValidationError("Layer 'features' must be a JSON object.");
                                                                                         }
                                                                                         const Json::Value& feats = j["features"];
                                                                                         std::vector<std::string> keys = feats.getMemberNames();
                                                                                         for (size_t i = 0; i < keys.size(); ++i) {
                                                                                             l.features[keys[i]] = Feature::from_json(feats[keys[i]], bin_ptr, bin_sz);
                                                                                         }
                                                                                     }
                                                                                     l.validate();
                                                                                     return l;
                                                                                 }

                                                                                 // =====================================================================
                                                                                 // Data Model 3: Metadata Implementation
                                                                                 // =====================================================================
                                                                                 Metadata::Metadata() : data(Json::objectValue) {}

                                                                                 Metadata::Metadata(const std::string& obj_name, const Json::Value& kv_data)
                                                                                 : object_name(obj_name),
                                                                                 data(kv_data.isNull() ? Json::Value(Json::objectValue) : kv_data) {
                                                                                     if (data.isObject() && data.isMember("object_name")) {
                                                                                         data.removeMember("object_name");
                                                                                     }
                                                                                     validate();
                                                                                 }

                                                                                 void Metadata::validate() const {
                                                                                     if (object_name.empty()) {
                                                                                         throw MetadataValidationError("Metadata must have a non-empty 'object_name' to differentiate it.");
                                                                                     }
                                                                                     if (!data.isObject()) {
                                                                                         throw MetadataValidationError("Metadata 'data' must be a key:value JSON object.");
                                                                                     }
                                                                                 }

                                                                                 Json::Value& Metadata::operator[](const std::string& key) {
                                                                                     if (key == "object_name") {
                                                                                         throw MetadataValidationError("Use .object_name directly to modify the required 'object_name' property.");
                                                                                     }
                                                                                     return data[key];
                                                                                 }

                                                                                 const Json::Value& Metadata::get(const std::string& key) const {
                                                                                     if (!data.isMember(key)) {
                                                                                         throw std::out_of_range("Metadata key '" + key + "' not found.");
                                                                                     }
                                                                                     return data[key];
                                                                                 }

                                                                                 Json::Value Metadata::to_json() const {
                                                                                     validate();
                                                                                     Json::Value out = data;
                                                                                     out["object_name"] = object_name;
                                                                                     return out;
                                                                                 }

                                                                                 Metadata Metadata::from_json(const Json::Value& j) {
                                                                                     if (!j.isObject()) {
                                                                                         throw MetadataValidationError("Metadata JSON root must be a key:value object.");
                                                                                     }
                                                                                     if (!j.isMember("object_name") || !j["object_name"].isString()) {
                                                                                         throw MetadataValidationError("Metadata object is missing required string 'object_name'.");
                                                                                     }
                                                                                     std::string name = j["object_name"].asString();
                                                                                     Json::Value copy_data = j;
                                                                                     copy_data.removeMember("object_name");
                                                                                     return Metadata(name, copy_data);
                                                                                 }

                                                                                 // =====================================================================
                                                                                 // Main Layerfile Driver Implementation
                                                                                 // =====================================================================
                                                                                 Layerfile::Layerfile(const std::string& filepath,
                                                                                                      const std::string& project_name,
                                                                                                      WarningHandler warn_cb)
                                                                                 : filepath_(filepath), project_name_(project_name), version_(2),
                                                                                 timestamp_(current_epoch()), warn_cb_(warn_cb) {
                                                                                     if (!ends_with(filepath_, ".lyr")) {
                                                                                         throw std::invalid_argument("Layerfile must have a '.lyr' extension.");
                                                                                     }
                                                                                     if (file_exists(filepath_)) {
                                                                                         load();
                                                                                     }
                                                                                 }

                                                                                 bool Layerfile::ends_with(const std::string& str, const std::string& suffix) {
                                                                                     if (str.length() < suffix.length()) return false;
                                                                                     return str.compare(str.length() - suffix.length(), suffix.length(), suffix) == 0;
                                                                                 }

                                                                                 bool Layerfile::file_exists(const std::string& path) {
                                                                                     std::ifstream f(path.c_str(), std::ios::binary);
                                                                                     return f.good();
                                                                                 }

                                                                                 void Layerfile::check_if_v1() const {
                                                                                     std::ifstream f(filepath_.c_str(), std::ios::binary);
                                                                                     if (!f.is_open()) return;
                                                                                     char header[16] = {0};
                                                                                     f.read(header, 16);
                                                                                     if (std::strncmp(header, "SQLite format 3", 15) == 0) {
                                                                                         throw LayerfileV1Error(
                                                                                             "'" + filepath_ + "' is a Layerfile v1 (SQLite) database. "
                                                                                             "Please use the v1 driver or a migration tool."
                                                                                         );
                                                                                     }
                                                                                 }

                                                                                 void Layerfile::load() {
                                                                                     check_if_v1();

                                                                                     ZipReader zip(filepath_);

                                                                                     if (!zip.has_file("in.txt")) {
                                                                                         throw LayerfileError("Invalid Layerfile: Missing 'in.txt'.");
                                                                                     }

                                                                                     std::string manifest_raw = zip.read_file("in.txt");
                                                                                     Json::Value manifest = parse_json_string(manifest_raw, "in.txt");

                                                                                     project_name_ = manifest.isMember("project_name") ? manifest["project_name"].asString() : "Untitled";
                                                                                     version_ = manifest.isMember("version") ? manifest["version"].asInt() : 2;
                                                                                     timestamp_ = manifest.isMember("timestamp") ? manifest["timestamp"].asInt64() : 0;

                                                                                     if (version_ != 2) {
                                                                                         throw LayerfileError("Unsupported Layerfile version: " + std::to_string(version_));
                                                                                     }

                                                                                     if (manifest.isMember("objects") && manifest["objects"].isObject()) {
                                                                                         const Json::Value& objs = manifest["objects"];

                                                                                         // 1. Load Stakes
                                                                                         if (objs.isMember("stakes") && objs["stakes"].isObject()) {
                                                                                             const Json::Value& stakes_map = objs["stakes"];
                                                                                             std::vector<std::string> ids = stakes_map.getMemberNames();
                                                                                             for (size_t i = 0; i < ids.size(); ++i) {
                                                                                                 std::string internal_path = stakes_map[ids[i]].asString();
                                                                                                 Json::Value s_json = parse_json_string(zip.read_file(internal_path), internal_path);
                                                                                                 stakes_[ids[i]] = Stake::from_json(s_json);
                                                                                             }
                                                                                         }

                                                                                         // 2. Load Layers
                                                                                         if (objs.isMember("layers") && objs["layers"].isObject()) {
                                                                                             const Json::Value& layers_map = objs["layers"];
                                                                                             std::vector<std::string> ids = layers_map.getMemberNames();
                                                                                             for (size_t i = 0; i < ids.size(); ++i) {
                                                                                                 std::string internal_path = layers_map[ids[i]].asString();
                                                                                                 std::string l_json_str = zip.read_file(internal_path);
                                                                                                 Json::Value l_json = parse_json_string(l_json_str, internal_path);

                                                                                                 std::string bin_path = "layers/" + ids[i] + "_points.bin";
                                                                                                 if (l_json.isMember("points_binary_file") && l_json["points_binary_file"].isString()) {
                                                                                                     bin_path = l_json["points_binary_file"].asString();
                                                                                                 }

                                                                                                 if (zip.has_file(bin_path)) {
                                                                                                     std::string bin_payload = zip.read_file(bin_path);
                                                                                                     layers_[ids[i]] = Layer::from_json(l_json, &bin_payload);
                                                                                                 } else {
                                                                                                     layers_[ids[i]] = Layer::from_json(l_json, nullptr);
                                                                                                 }
                                                                                             }
                                                                                         }

                                                                                         // 3. Load Metadata
                                                                                         if (objs.isMember("metadata") && objs["metadata"].isObject()) {
                                                                                             const Json::Value& meta_map = objs["metadata"];
                                                                                             std::vector<std::string> ids = meta_map.getMemberNames();
                                                                                             for (size_t i = 0; i < ids.size(); ++i) {
                                                                                                 std::string internal_path = meta_map[ids[i]].asString();
                                                                                                 Json::Value m_json = parse_json_string(zip.read_file(internal_path), internal_path);
                                                                                                 metadata_[ids[i]] = Metadata::from_json(m_json);
                                                                                             }
                                                                                         }
                                                                                     }
                                                                                 }

                                                                                 void Layerfile::convert_layer_to_binary(const std::string& layer_id) {
                                                                                     Layer& layer = get_layer_mutable(layer_id);
                                                                                     layer.convert_to_binary();
                                                                                     timestamp_ = current_epoch();
                                                                                 }

                                                                                 void Layerfile::convert_layer_to_json(const std::string& layer_id) {
                                                                                     Layer& layer = get_layer_mutable(layer_id);
                                                                                     layer.convert_to_json();
                                                                                     timestamp_ = current_epoch();
                                                                                 }

                                                                                 void Layerfile::convert_all_layers_to_binary() {
                                                                                     for (std::map<std::string, Layer>::iterator it = layers_.begin(); it != layers_.end(); ++it) {
                                                                                         it->second.convert_to_binary();
                                                                                     }
                                                                                     timestamp_ = current_epoch();
                                                                                 }

                                                                                 void Layerfile::convert_all_layers_to_json() {
                                                                                     for (std::map<std::string, Layer>::iterator it = layers_.begin(); it != layers_.end(); ++it) {
                                                                                         it->second.convert_to_json();
                                                                                     }
                                                                                     timestamp_ = current_epoch();
                                                                                 }

                                                                                 std::string Layerfile::resolve_layer_stake(const std::string& stake_id) {
                                                                                     std::map<std::string, Stake>::iterator it = stakes_.find(stake_id);
                                                                                     if (it == stakes_.end()) {
                                                                                         throw LayerValidationError("Cannot associate layer with stake '" + stake_id + "': Stake does not exist.");
                                                                                     }

                                                                                     if (it->second.stake_type == "reference") {
                                                                                         std::string new_hub_id = stake_id + "_hub";
                                                                                         int counter = 1;
                                                                                         while (stakes_.find(new_hub_id) != stakes_.end()) {
                                                                                             new_hub_id = stake_id + "_hub_" + std::to_string(counter++);
                                                                                         }

                                                                                         if (warn_cb_) {
                                                                                             warn_cb_("Reference stake '" + stake_id + "' was selected as a layer point of reference. "
                                                                                             "Automatically generating an identical hub stake with ID '" + new_hub_id + "'.");
                                                                                         }

                                                                                         Stake hub_copy = it->second;
                                                                                         hub_copy.stake_type = "hub";
                                                                                         if (!hub_copy.name.empty()) {
                                                                                             hub_copy.name += " (Promoted Hub)";
                                                                                         }
                                                                                         add_stake(new_hub_id, hub_copy);
                                                                                         return new_hub_id;
                                                                                     }
                                                                                     return stake_id;
                                                                                 }

                                                                                 const std::string& Layerfile::project_name() const { return project_name_; }
                                                                                 void Layerfile::set_project_name(const std::string& name) { project_name_ = name; timestamp_ = current_epoch(); }
                                                                                 int Layerfile::version() const { return version_; }
                                                                                 int64_t Layerfile::timestamp() const { return timestamp_; }

                                                                                 void Layerfile::add_stake(const std::string& stake_id, const Stake& stake) {
                                                                                     stake.validate();
                                                                                     stakes_[stake_id] = stake;
                                                                                     timestamp_ = current_epoch();
                                                                                 }

                                                                                 const Stake& Layerfile::get_stake(const std::string& stake_id) const {
                                                                                     std::map<std::string, Stake>::const_iterator it = stakes_.find(stake_id);
                                                                                     if (it == stakes_.end()) throw std::out_of_range("No stake found with ID '" + stake_id + "'.");
                                                                                     return it->second;
                                                                                 }

                                                                                 void Layerfile::remove_stake(const std::string& stake_id) {
                                                                                     if (stakes_.find(stake_id) == stakes_.end()) {
                                                                                         throw std::out_of_range("No stake found with ID '" + stake_id + "'.");
                                                                                     }
                                                                                     std::vector<std::string> dependent_layers;
                                                                                     for (std::map<std::string, Layer>::const_iterator it = layers_.begin(); it != layers_.end(); ++it) {
                                                                                         if (it->second.stake_id == stake_id) {
                                                                                             dependent_layers.push_back(it->first);
                                                                                         }
                                                                                     }
                                                                                     if (!dependent_layers.empty()) {
                                                                                         std::string list_str;
                                                                                         for (size_t i = 0; i < dependent_layers.size(); ++i) {
                                                                                             if (i > 0) list_str += ", ";
                                                                                             list_str += dependent_layers[i];
                                                                                         }
                                                                                         throw StakeInUseError(
                                                                                             "Cannot delete stake '" + stake_id + "' because it is referenced by layer(s): [" + list_str + "]."
                                                                                         );
                                                                                     }
                                                                                     stakes_.erase(stake_id);
                                                                                     timestamp_ = current_epoch();
                                                                                 }

                                                                                 std::vector<std::string> Layerfile::list_stakes() const {
                                                                                     std::vector<std::string> ids;
                                                                                     for (std::map<std::string, Stake>::const_iterator it = stakes_.begin(); it != stakes_.end(); ++it) {
                                                                                         ids.push_back(it->first);
                                                                                     }
                                                                                     return ids;
                                                                                 }

                                                                                 void Layerfile::add_layer(const std::string& layer_id, Layer layer) {
                                                                                     layer.validate();
                                                                                     layer.stake_id = resolve_layer_stake(layer.stake_id);
                                                                                     layer.check_category_composition(warn_cb_);
                                                                                     layers_[layer_id] = layer;
                                                                                     timestamp_ = current_epoch();
                                                                                 }

                                                                                 void Layerfile::add_layer(const std::string& layer_id, Layer layer, bool use_binary_points) {
                                                                                     if (use_binary_points) {
                                                                                         layer.convert_to_binary();
                                                                                     } else {
                                                                                         layer.convert_to_json();
                                                                                     }
                                                                                     add_layer(layer_id, layer);
                                                                                 }

                                                                                 const Layer& Layerfile::get_layer(const std::string& layer_id) const {
                                                                                     std::map<std::string, Layer>::const_iterator it = layers_.find(layer_id);
                                                                                     if (it == layers_.end()) throw std::out_of_range("No layer found with ID '" + layer_id + "'.");
                                                                                     return it->second;
                                                                                 }

                                                                                 Layer& Layerfile::get_layer_mutable(const std::string& layer_id) {
                                                                                     std::map<std::string, Layer>::iterator it = layers_.find(layer_id);
                                                                                     if (it == layers_.end()) throw std::out_of_range("No layer found with ID '" + layer_id + "'.");
                                                                                     return it->second;
                                                                                 }

                                                                                 void Layerfile::set_layer_binary_mode(const std::string& layer_id, bool use_binary_points) {
                                                                                     if (use_binary_points) {
                                                                                         convert_layer_to_binary(layer_id);
                                                                                     } else {
                                                                                         convert_layer_to_json(layer_id);
                                                                                     }
                                                                                 }

                                                                                 std::string Layerfile::change_layer_stake(const std::string& layer_id,
                                                                                                                           const std::string& new_stake_id,
                                                                                                                           bool copy_existing) {
                                                                                     std::map<std::string, Layer>::iterator it = layers_.find(layer_id);
                                                                                     if (it == layers_.end()) throw std::out_of_range("No layer found with ID '" + layer_id + "'.");

                                                                                     std::string resolved_id;
                                                                                     if (copy_existing) {
                                                                                         if (stakes_.find(new_stake_id) != stakes_.end()) {
                                                                                             throw LayerfileError("Stake ID '" + new_stake_id + "' already exists.");
                                                                                         }
                                                                                         Stake copy_stake = get_stake(it->second.stake_id);
                                                                                         add_stake(new_stake_id, copy_stake);
                                                                                         resolved_id = new_stake_id;
                                                                                     } else {
                                                                                         resolved_id = resolve_layer_stake(new_stake_id);
                                                                                     }

                                                                                     it->second.stake_id = resolved_id;
                                                                                     timestamp_ = current_epoch();
                                                                                     return resolved_id;
                                                                                                                           }

                                                                                                                           void Layerfile::remove_layer(const std::string& layer_id) {
                                                                                                                               layers_.erase(layer_id);
                                                                                                                               timestamp_ = current_epoch();
                                                                                                                           }

                                                                                                                           std::vector<std::string> Layerfile::list_layers() const {
                                                                                                                               std::vector<std::string> ids;
                                                                                                                               for (std::map<std::string, Layer>::const_iterator it = layers_.begin(); it != layers_.end(); ++it) {
                                                                                                                                   ids.push_back(it->first);
                                                                                                                               }
                                                                                                                               return ids;
                                                                                                                           }

                                                                                                                           void Layerfile::add_metadata(const std::string& metadata_id, const Metadata& meta) {
                                                                                                                               meta.validate();
                                                                                                                               metadata_[metadata_id] = meta;
                                                                                                                               timestamp_ = current_epoch();
                                                                                                                           }

                                                                                                                           const Metadata& Layerfile::get_metadata(const std::string& metadata_id) const {
                                                                                                                               std::map<std::string, Metadata>::const_iterator it = metadata_.find(metadata_id);
                                                                                                                               if (it == metadata_.end()) throw std::out_of_range("No metadata found with ID '" + metadata_id + "'.");
                                                                                                                               return it->second;
                                                                                                                           }

                                                                                                                           std::map<std::string, std::string> Layerfile::list_metadata_names() const {
                                                                                                                               std::map<std::string, std::string> result;
                                                                                                                               for (std::map<std::string, Metadata>::const_iterator it = metadata_.begin(); it != metadata_.end(); ++it) {
                                                                                                                                   result[it->first] = it->second.object_name;
                                                                                                                               }
                                                                                                                               return result;
                                                                                                                           }

                                                                                                                           void Layerfile::remove_metadata(const std::string& metadata_id) {
                                                                                                                               metadata_.erase(metadata_id);
                                                                                                                               timestamp_ = current_epoch();
                                                                                                                           }

                                                                                                                           std::vector<std::string> Layerfile::list_metadata() const {
                                                                                                                               std::vector<std::string> ids;
                                                                                                                               for (std::map<std::string, Metadata>::const_iterator it = metadata_.begin(); it != metadata_.end(); ++it) {
                                                                                                                                   ids.push_back(it->first);
                                                                                                                               }
                                                                                                                               return ids;
                                                                                                                           }

                                                                                                                           void Layerfile::save() {
                                                                                                                               timestamp_ = current_epoch();

                                                                                                                               Json::Value manifest(Json::objectValue);
                                                                                                                               manifest["project_name"] = project_name_;
                                                                                                                               manifest["version"] = version_;
                                                                                                                               manifest["timestamp"] = static_cast<Json::Int64>(timestamp_);

                                                                                                                               Json::Value objects_reg(Json::objectValue);
                                                                                                                               objects_reg["layers"] = Json::Value(Json::objectValue);
                                                                                                                               objects_reg["stakes"] = Json::Value(Json::objectValue);
                                                                                                                               objects_reg["metadata"] = Json::Value(Json::objectValue);

                                                                                                                               Json::Value binary_files_manifest(Json::objectValue);

                                                                                                                               ZipWriter zip(filepath_);

                                                                                                                               // 1. Write Stakes
                                                                                                                               for (std::map<std::string, Stake>::const_iterator it = stakes_.begin(); it != stakes_.end(); ++it) {
                                                                                                                                   std::string path = "stakes/" + it->first + ".json";
                                                                                                                                   objects_reg["stakes"][it->first] = path;
                                                                                                                                   zip.add_file(path, serialize_json(it->second.to_json()));
                                                                                                                               }

                                                                                                                               // 2. Write Layers
                                                                                                                               for (std::map<std::string, Layer>::const_iterator it = layers_.begin(); it != layers_.end(); ++it) {
                                                                                                                                   std::string json_path = "layers/" + it->first + ".json";
                                                                                                                                   objects_reg["layers"][it->first] = json_path;

                                                                                                                                   if (it->second.use_binary_points) {
                                                                                                                                       std::string bin_path = "layers/" + it->first + "_points.bin";
                                                                                                                                       std::string bin_blob;
                                                                                                                                       Json::Value layer_json = it->second.to_json_and_binary(bin_path, bin_blob, warn_cb_);
                                                                                                                                       zip.add_file(json_path, serialize_json(layer_json));
                                                                                                                                       zip.add_file(bin_path, bin_blob);
                                                                                                                                       binary_files_manifest[it->first] = bin_path;
                                                                                                                                   } else {
                                                                                                                                       zip.add_file(json_path, serialize_json(it->second.to_json(warn_cb_)));
                                                                                                                                   }
                                                                                                                               }

                                                                                                                               // 3. Write Metadata
                                                                                                                               for (std::map<std::string, Metadata>::const_iterator it = metadata_.begin(); it != metadata_.end(); ++it) {
                                                                                                                                   std::string path = "metadata/" + it->first + ".json";
                                                                                                                                   objects_reg["metadata"][it->first] = path;
                                                                                                                                   zip.add_file(path, serialize_json(it->second.to_json()));
                                                                                                                               }

                                                                                                                               manifest["objects"] = objects_reg;
                                                                                                                               if (!binary_files_manifest.empty()) {
                                                                                                                                   manifest["layer_binary_files"] = binary_files_manifest;
                                                                                                                               }

                                                                                                                               // 4. Write in.txt
                                                                                                                               zip.add_file("in.txt", serialize_json(manifest));
                                                                                                                               zip.finalize();
                                                                                                                           }

} // namespace lyr
