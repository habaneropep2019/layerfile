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

#ifndef LAYERFILE_HPP
#define LAYERFILE_HPP

#include <string>
#include <vector>
#include <map>
#include <cstdint>
#include <stdexcept>
#include <functional>

#if defined(__has_include)
#if __has_include(<json/json.h>)
#include <json/json.h>
#elif __has_include(<jsoncpp/json/json.h>)
#include <jsoncpp/json/json.h>
#else
#include <json/json.h>
#endif
#else
#include <json/json.h>
#endif

namespace lyr {

    // =====================================================================
    // Exceptions
    // =====================================================================
    class LayerfileError : public std::runtime_error {
    public:
        explicit LayerfileError(const std::string& msg);
    };

    class LayerfileV1Error : public LayerfileError {
    public:
        explicit LayerfileV1Error(const std::string& msg);
    };

    class StakeValidationError : public LayerfileError {
    public:
        explicit StakeValidationError(const std::string& msg);
    };

    class StakeInUseError : public LayerfileError {
    public:
        explicit StakeInUseError(const std::string& msg);
    };

    class LayerValidationError : public LayerfileError {
    public:
        explicit LayerValidationError(const std::string& msg);
    };

    class MetadataValidationError : public LayerfileError {
    public:
        explicit MetadataValidationError(const std::string& msg);
    };

    // =====================================================================
    // Utilities & Warning Callback
    // =====================================================================
    int64_t current_epoch();

    using WarningHandler = std::function<void(const std::string&)>;
    void default_warning_handler(const std::string& msg);

    // =====================================================================
    // Data Model 1: Stake
    // =====================================================================
    struct Stake {
        double latitude;
        double longitude;
        double elevation;
        std::string stake_type; // "hub" or "reference"
        int64_t timestamp;
        std::string name;       // Empty string serializes as null
        std::string notes;      // Empty string serializes as null
        Json::Value metadata;   // Must be Json::objectValue

        Stake();
        Stake(double lat, double lon, double elev, const std::string& type,
              const std::string& stake_name = "", const std::string& stake_notes = "",
              const Json::Value& meta = Json::Value(Json::objectValue), int64_t ts = -1);

        void validate() const;
        Json::Value to_json() const;
        static Stake from_json(const Json::Value& j);
    };

    // =====================================================================
    // Binary Point Column Container (For High-Speed Point Clouds)
    // =====================================================================
    enum class ColumnType {
        Float64,
        Int64,
        UInt8,
        String,
        Json
    };

    struct PointColumn {
        std::string name;
        ColumnType type;
        std::vector<double> f64_values;
        std::vector<int64_t> i64_values;
        std::vector<uint8_t> u8_values;
        std::vector<std::string> str_values;
        std::vector<uint8_t> validity_mask; // Bit-packed (1 bit per row)

        PointColumn();
        PointColumn(const std::string& col_name, ColumnType col_type);

        size_t size() const;
        bool is_valid(size_t row_idx) const;
    };

    // =====================================================================
    // Data Model 2: Feature & Layer
    // =====================================================================
    struct Feature {
        std::string category;     // "sub-surface", "surface", "supra-surface"
        std::string feature_type; // Default "line" (or "point_cloud", etc.)
        std::vector<Json::Value> points;
        Json::Value data;         // Must be Json::objectValue

        Feature();
        explicit Feature(const std::string& cat, const std::string& type = "line");

        // Standard JSON Point API
        static void validate_point(const Json::Value& pt, size_t idx = 0);
        void add_point(double latitude, double longitude,
                       const Json::Value& extra_attributes = Json::Value(Json::objectValue));

        // High-Performance Columnar / Point-Cloud API
        size_t point_count() const;
        bool has_columnar_data() const;
        void set_coordinates_columnar(const std::vector<double>& latitudes,
                                      const std::vector<double>& longitudes);
        void set_float64_column(const std::string& attr_name, const std::vector<double>& values);
        void set_int64_column(const std::string& attr_name, const std::vector<int64_t>& values);
        void set_uint8_column(const std::string& attr_name, const std::vector<uint8_t>& values);
        void set_string_column(const std::string& attr_name, const std::vector<std::string>& values);

        const std::vector<PointColumn>& get_columns() const;
        const PointColumn& get_column(const std::string& attr_name) const;
        const std::vector<Json::Value>& materialize_points();

        // Bidirectional Conversion Functions
        void convert_to_binary();
        void convert_to_json();

        void validate() const;
        Json::Value to_json() const;
        Json::Value to_binary_json(std::string& binary_stream_append) const;

        static Feature from_json(const Json::Value& j,
                                 const uint8_t* bin_data = nullptr,
                                 size_t bin_size = 0);

    private:
        mutable std::vector<PointColumn> columns_;
        mutable bool columns_authoritative_;

        void sync_columns_from_points() const;
        void sync_points_from_columns();
    };

    struct Layer {
        std::string stake_id;
        std::string name;
        int64_t timestamp;
        std::map<std::string, Feature> features;
        Json::Value metadata;    // Must be Json::objectValue
        bool use_binary_points;  // When true, saves points to layers/<layer_id>_points.bin

        Layer();
        explicit Layer(const std::string& stake,
                       const std::string& layer_name = "",
                       bool binary_points = false);

        void add_feature(const std::string& feature_id, const Feature& feat,
                         WarningHandler warn_cb = default_warning_handler);
        void check_category_composition(WarningHandler warn_cb = default_warning_handler) const;

        // Bidirectional Conversion Functions
        void convert_to_binary();
        void convert_to_json();

        void validate() const;

        // Pure JSON Serialization
        Json::Value to_json(WarningHandler warn_cb = default_warning_handler) const;

        // Hybrid JSON + Binary Points Serialization
        Json::Value to_json_and_binary(const std::string& binary_internal_path,
                                       std::string& out_binary_blob,
                                       WarningHandler warn_cb = default_warning_handler) const;

                                       static Layer from_json(const Json::Value& j,
                                                              const std::string* binary_blob = nullptr);
    };

    // =====================================================================
    // Data Model 3: Metadata
    // =====================================================================
    struct Metadata {
        std::string object_name;
        Json::Value data; // Must be Json::objectValue

        Metadata();
        explicit Metadata(const std::string& obj_name,
                          const Json::Value& kv_data = Json::Value(Json::objectValue));

        void validate() const;
        Json::Value& operator[](const std::string& key);
        const Json::Value& get(const std::string& key) const;
        Json::Value to_json() const;
        static Metadata from_json(const Json::Value& j);
    };

    // =====================================================================
    // Main Layerfile Driver Class
    // =====================================================================
    class Layerfile {
    public:
        explicit Layerfile(const std::string& filepath,
                           const std::string& project_name = "Untitled Project",
                           WarningHandler warn_cb = default_warning_handler);

        // Header Properties
        const std::string& project_name() const;
        void set_project_name(const std::string& name);
        int version() const;
        int64_t timestamp() const;

        // Bidirectional Point Conversion Functions
        void convert_layer_to_binary(const std::string& layer_id);
        void convert_layer_to_json(const std::string& layer_id);
        void convert_all_layers_to_binary();
        void convert_all_layers_to_json();

        // Stake Management
        void add_stake(const std::string& stake_id, const Stake& stake);
        const Stake& get_stake(const std::string& stake_id) const;
        void remove_stake(const std::string& stake_id);
        std::vector<std::string> list_stakes() const;

        // Layer Management
        void add_layer(const std::string& layer_id, Layer layer);
        void add_layer(const std::string& layer_id, Layer layer, bool use_binary_points);
        const Layer& get_layer(const std::string& layer_id) const;
        Layer& get_layer_mutable(const std::string& layer_id);
        void set_layer_binary_mode(const std::string& layer_id, bool use_binary_points);
        std::string change_layer_stake(const std::string& layer_id,
                                       const std::string& new_stake_id,
                                       bool copy_existing = false);
        void remove_layer(const std::string& layer_id);
        std::vector<std::string> list_layers() const;

        // Metadata Management
        void add_metadata(const std::string& metadata_id, const Metadata& meta);
        const Metadata& get_metadata(const std::string& metadata_id) const;
        std::map<std::string, std::string> list_metadata_names() const;
        void remove_metadata(const std::string& metadata_id);
        std::vector<std::string> list_metadata() const;

        // Persistence
        void save();

    private:
        std::string filepath_;
        std::string project_name_;
        int version_;
        int64_t timestamp_;
        WarningHandler warn_cb_;

        std::map<std::string, Stake> stakes_;
        std::map<std::string, Layer> layers_;
        std::map<std::string, Metadata> metadata_;

        static bool ends_with(const std::string& str, const std::string& suffix);
        static bool file_exists(const std::string& path);
        void check_if_v1() const;
        void load();
        std::string resolve_layer_stake(const std::string& stake_id);
    };

} // namespace lyr

#endif // LAYERFILE_HPP
