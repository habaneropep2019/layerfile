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

// Platform-specific ZIP / Compression backend selection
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

        // -----------------------------------------------------------------
        // Cross-Platform ZIP Abstraction
        //   - Windows (_WIN32): Uses miniz
        //   - Linux / POSIX:    Uses native <zlib.h> (-lz) with PKZIP framing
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

        // Little-endian binary helpers for standard PKZIP headers
        inline uint16_t read_le16(const uint8_t* p) {
            return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
        }

        inline uint32_t read_le32(const uint8_t* p) {
            return static_cast<uint32_t>(p[0]) |
            (static_cast<uint32_t>(p[1]) << 8) |
            (static_cast<uint32_t>(p[2]) << 16) |
            (static_cast<uint32_t>(p[3]) << 24);
        }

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

                // Locate End of Central Directory (EOCD) signature (0x06054b50)
                size_t max_back = buf_.size() > 65557 ? buf_.size() - 65557 : 0;
                size_t eocd_pos = std::string::npos;
                for (size_t i = buf_.size() - 22; ; --i) {
                    if (read_le32(&buf_[i]) == 0x06054b50) {
                        eocd_pos = i;
                        break;
                    }
                    if (i == max_back) break;
                }
                if (eocd_pos == std::string::npos) {
                    throw LayerfileError("'" + filepath + "' is not a valid Layerfile v2 ZIP archive (Missing EOCD).");
                }

                uint16_t total_entries = read_le16(&buf_[eocd_pos + 10]);
                uint32_t cd_offset = read_le32(&buf_[eocd_pos + 16]);

                size_t pos = cd_offset;
                for (uint16_t i = 0; i < total_entries; ++i) {
                    if (pos + 46 > buf_.size() || read_le32(&buf_[pos]) != 0x02014b50) {
                        throw LayerfileError("Corrupted Central Directory in '" + filepath + "'.");
                    }
                    EntryMeta meta;
                    meta.method              = read_le16(&buf_[pos + 10]);
                    meta.crc                 = read_le32(&buf_[pos + 16]);
                    meta.comp_size           = read_le32(&buf_[pos + 20]);
                    meta.uncomp_size         = read_le32(&buf_[pos + 24]);
                    uint16_t name_len        = read_le16(&buf_[pos + 28]);
                    uint16_t extra_len       = read_le16(&buf_[pos + 30]);
                    uint16_t comment_len     = read_le16(&buf_[pos + 32]);
                    meta.local_header_offset = read_le32(&buf_[pos + 42]);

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

                if (lh_pos + 30 > buf_.size() || read_le32(&buf_[lh_pos]) != 0x04034b50) {
                    throw LayerfileError("Corrupted Local File Header for '" + internal_path + "'.");
                }

                uint16_t name_len  = read_le16(&buf_[lh_pos + 26]);
                uint16_t extra_len = read_le16(&buf_[lh_pos + 28]);
                size_t data_pos    = lh_pos + 30 + name_len + extra_len;

                if (data_pos + meta.comp_size > buf_.size()) {
                    throw LayerfileError("Truncated data stream for '" + internal_path + "'.");
                }

                std::string output;
                if (meta.method == 0) {
                    // Stored (uncompressed)
                    output.assign(reinterpret_cast<const char*>(&buf_[data_pos]), meta.comp_size);
                } else if (meta.method == 8) {
                    // Deflated (decompress with zlib raw inflate: -MAX_WBITS)
                    output.resize(meta.uncomp_size);
                    z_stream strm;
                    std::memset(&strm, 0, sizeof(strm));
                    strm.next_in   = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(&buf_[data_pos]));
                    strm.avail_in  = meta.comp_size;
                    strm.next_out  = reinterpret_cast<Bytef*>(&output[0]);
                    strm.avail_out = meta.uncomp_size;

                    if (inflateInit2(&strm, -MAX_WBITS) != Z_OK) {
                        throw LayerfileError("zlib inflateInit2 failed for '" + internal_path + "'.");
                    }
                    int ret = inflate(&strm, Z_FINISH);
                    inflateEnd(&strm);

                    if (ret != Z_STREAM_END) {
                        throw LayerfileError("zlib decompression error for '" + internal_path + "'.");
                    }
                } else {
                    throw LayerfileError("Unsupported ZIP compression method (" +
                    std::to_string(meta.method) + ") in '" + internal_path + "'.");
                }

                // Verify CRC32 checksum via zlib
                uLong calc_crc = crc32(0L, Z_NULL, 0);
                calc_crc = crc32(calc_crc, reinterpret_cast<const Bytef*>(output.data()), output.size());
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
                // 1. Compute CRC32 using zlib
                uLong file_crc = crc32(0L, Z_NULL, 0);
                file_crc = crc32(file_crc, reinterpret_cast<const Bytef*>(content.data()), content.size());

                // 2. Compress using raw DEFLATE via zlib (-MAX_WBITS omits zlib header for PKZIP)
                z_stream strm;
                std::memset(&strm, 0, sizeof(strm));
                if (deflateInit2(&strm, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
                    throw LayerfileError("zlib deflateInit2 failed for '" + internal_path + "'.");
                }

                uLong bound = deflateBound(&strm, content.size());
                std::vector<uint8_t> comp_buf(bound);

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

                // 3. Write PKZIP Local File Header (0x04034b50)
                write_le32(out_, 0x04034b50); // Signature
                write_le16(out_, 20);         // Version needed to extract (2.0)
                write_le16(out_, 0);          // General purpose bit flag
                write_le16(out_, 8);          // Compression method (8 = Deflate)
                write_le16(out_, 0);          // Last mod file time
                write_le16(out_, 0);          // Last mod file date
                write_le32(out_, static_cast<uint32_t>(file_crc));
                write_le32(out_, static_cast<uint32_t>(comp_size));
                write_le32(out_, static_cast<uint32_t>(content.size()));
                write_le16(out_, static_cast<uint16_t>(internal_path.size()));
                write_le16(out_, 0);          // Extra field length
                out_.write(internal_path.data(), internal_path.size());
                out_.write(reinterpret_cast<const char*>(comp_buf.data()), comp_size);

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

                // Write Central Directory Headers (0x02014b50)
                for (size_t i = 0; i < entries_.size(); ++i) {
                    const WrittenEntry& e = entries_[i];
                    write_le32(out_, 0x02014b50); // Signature
                    write_le16(out_, 20);         // Version made by
                    write_le16(out_, 20);         // Version needed to extract
                    write_le16(out_, 0);          // General purpose bit flag
                    write_le16(out_, 8);          // Compression method (8 = Deflate)
                    write_le16(out_, 0);          // File time
                    write_le16(out_, 0);          // File date
                    write_le32(out_, e.crc);
                    write_le32(out_, e.comp_size);
                    write_le32(out_, e.uncomp_size);
                    write_le16(out_, static_cast<uint16_t>(e.name.size()));
                    write_le16(out_, 0);          // Extra field length
                    write_le16(out_, 0);          // File comment length
                    write_le16(out_, 0);          // Disk number start
                    write_le16(out_, 0);          // Internal file attributes
                    write_le32(out_, 0);          // External file attributes
                    write_le32(out_, e.offset);
                    out_.write(e.name.data(), e.name.size());
                }

                uint32_t cd_size = static_cast<uint32_t>(out_.tellp()) - cd_offset;

                // Write End of Central Directory Record (0x06054b50)
                write_le32(out_, 0x06054b50);
                write_le16(out_, 0); // Number of this disk
                write_le16(out_, 0); // Disk where central directory starts
                write_le16(out_, static_cast<uint16_t>(entries_.size()));
                write_le16(out_, static_cast<uint16_t>(entries_.size()));
                write_le32(out_, cd_size);
                write_le32(out_, cd_offset);
                write_le16(out_, 0); // Comment length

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
    Feature::Feature() : feature_type("line"), data(Json::objectValue) {}

    Feature::Feature(const std::string& cat, const std::string& type)
    : category(cat), feature_type(type), data(Json::objectValue) {}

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
        Json::Value pt = extra_attributes;
        pt["latitude"] = latitude;
        pt["longitude"] = longitude;
        validate_point(pt, points.size());
        points.push_back(pt);
    }

    void Feature::validate() const {
        if (category != "sub-surface" && category != "surface" && category != "supra-surface") {
            throw LayerValidationError("Invalid feature category '" + category + "'.");
        }
        if (feature_type.empty()) {
            throw LayerValidationError("feature_type cannot be empty.");
        }
        if (feature_type == "line" && points.empty()) {
            throw LayerValidationError("A 'line' feature must contain at least one point.");
        }
        for (size_t i = 0; i < points.size(); ++i) {
            validate_point(points[i], i);
        }
        if (!data.isObject()) {
            throw LayerValidationError("Feature 'data' must be a JSON object.");
        }
    }

    Json::Value Feature::to_json() const {
        validate();
        Json::Value j(Json::objectValue);
        j["category"] = category;
        j["feature_type"] = feature_type;

        Json::Value pts_arr(Json::arrayValue);
        for (size_t i = 0; i < points.size(); ++i) {
            pts_arr.append(points[i]);
        }
        j["points"] = pts_arr;
        j["data"] = data;
        return j;
    }

    Feature Feature::from_json(const Json::Value& j) {
        if (!j.isObject() || !j.isMember("category") || !j.isMember("feature_type")) {
            throw LayerValidationError("Feature JSON missing 'category' or 'feature_type'.");
        }
        Feature f(j["category"].asString(), j["feature_type"].asString());
        if (j.isMember("points")) {
            if (!j["points"].isArray()) {
                throw LayerValidationError("Feature 'points' must be an array.");
            }
            for (Json::ArrayIndex i = 0; i < j["points"].size(); ++i) {
                f.points.push_back(j["points"][i]);
            }
        }
        if (j.isMember("data") && !j["data"].isNull()) {
            f.data = j["data"];
        }
        f.validate();
        return f;
    }

    Layer::Layer() : timestamp(current_epoch()), metadata(Json::objectValue) {}

    Layer::Layer(const std::string& stake, const std::string& layer_name)
    : stake_id(stake), name(layer_name), timestamp(current_epoch()), metadata(Json::objectValue) {
        validate();
    }

    void Layer::add_feature(const std::string& feature_id, const Feature& feat, WarningHandler warn_cb) {
        feat.validate();
        features[feature_id] = feat;
        timestamp = current_epoch();
        check_category_composition(warn_cb);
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

    Layer Layer::from_json(const Json::Value& j) {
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

        if (j.isMember("features")) {
            if (!j["features"].isObject()) {
                throw LayerValidationError("Layer 'features' must be a JSON object.");
            }
            const Json::Value& feats = j["features"];
            std::vector<std::string> keys = feats.getMemberNames();
            for (size_t i = 0; i < keys.size(); ++i) {
                l.features[keys[i]] = Feature::from_json(feats[keys[i]]);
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
                    Json::Value l_json = parse_json_string(zip.read_file(internal_path), internal_path);
                    layers_[ids[i]] = Layer::from_json(l_json);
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

    const Layer& Layerfile::get_layer(const std::string& layer_id) const {
        std::map<std::string, Layer>::const_iterator it = layers_.find(layer_id);
        if (it == layers_.end()) throw std::out_of_range("No layer found with ID '" + layer_id + "'.");
        return it->second;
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

                                                  ZipWriter zip(filepath_);

                                                  for (std::map<std::string, Stake>::const_iterator it = stakes_.begin(); it != stakes_.end(); ++it) {
                                                      std::string path = "stakes/" + it->first + ".json";
                                                      objects_reg["stakes"][it->first] = path;
                                                      zip.add_file(path, serialize_json(it->second.to_json()));
                                                  }

                                                  for (std::map<std::string, Layer>::const_iterator it = layers_.begin(); it != layers_.end(); ++it) {
                                                      std::string path = "layers/" + it->first + ".json";
                                                      objects_reg["layers"][it->first] = path;
                                                      zip.add_file(path, serialize_json(it->second.to_json(warn_cb_)));
                                                  }

                                                  for (std::map<std::string, Metadata>::const_iterator it = metadata_.begin(); it != metadata_.end(); ++it) {
                                                      std::string path = "metadata/" + it->first + ".json";
                                                      objects_reg["metadata"][it->first] = path;
                                                      zip.add_file(path, serialize_json(it->second.to_json()));
                                                  }

                                                  manifest["objects"] = objects_reg;
                                                  zip.add_file("in.txt", serialize_json(manifest));
                                                  zip.finalize();
                                              }

} // namespace lyr
