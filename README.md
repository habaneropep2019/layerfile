# Layerfile (`.lyr`) Version 2: Format Specification & Guide

[![Format Version](https://img.shields.io/badge/Layerfile-v2.0-blue.svg)](#)
[![Container](https://img.shields.io/badge/Container-ZIP_/_JSON_/_Binary-success.svg)](#)
[![Python Compatibility](https://img.shields.io/badge/Python-3.10+-yellow.svg)](#)
[![C++ Standard](https://img.shields.io/badge/C++-11-00599C.svg)](#7-c11-driver-libcpplayerfile)
[![Spec License: CC BY-SA 4.0](https://img.shields.io/badge/Spec_License-CC_BY--SA_4.0-lightgrey.svg)](https://creativecommons.org/licenses/by-sa/4.0/)
[![Python License: MPL 2.0](https://img.shields.io/badge/Python_Driver-MPL_2.0-orange.svg)](https://mozilla.org/MPL/2.0/)
[![C++ License: LGPL 2.1+](https://img.shields.io/badge/libcpplayerfile-LGPL_2.1+-blueviolet.svg)](https://www.gnu.org/licenses/old-licenses/lgpl-2.1.html)

A **Layerfile (`.lyr`)** is a portable spatial and design project container designed for speed, simplicity, and human-readability.

## Table of Contents
- [1. Overview & Philosophy](#1-overview--philosophy)
- [2. Archive Architecture](#2-archive-architecture)
  - [The Manifest (`in.txt`)](#the-manifest-intxt)
- [3. Object Type 1: Stakes](#3-object-type-1-stakes)
  - [Stake Types](#stake-types)
  - [Stake Schema](#stake-schema)
- [4. Object Type 2: Layers & Features](#4-object-type-2-layers--features)
  - [Relational Stake Rules](#relational-stake-rules)
  - [Layer Schema](#layer-schema)
  - [Features & Points](#features--points)
  - [Binary Point Cloud Extension (`LYRB`)](#binary-point-cloud-extension-lyrb)
    - [Why Binary Points?](#why-binary-points)
    - [Binary File Structure (`<layer_id>_points.bin`)](#binary-file-structure-layer_id_pointsbin)
    - [Feature Binary Descriptor (`binary_points`)](#feature-binary-descriptor-binary_points)
  - [Bidirectional Point Format Conversion (JSON ⇄ Binary)](#bidirectional-point-format-conversion-json--binary)
- [5. Object Type 3: Metadata](#5-object-type-3-metadata)
  - [Multiple Metadata Objects & Differentiation](#multiple-metadata-objects--differentiation)
  - [Metadata Schema & Structure](#metadata-schema--structure)
- [6. Validation & Rule Matrix](#6-validation--rule-matrix)
- [7. C++11 Driver (`libcpplayerfile`)](#7-c11-driver-libcpplayerfile)
  - [Dependencies](#dependencies)
  - [Building & Installing as a Shared Library on Linux](#building--installing-as-a-shared-library-on-linux)
  - [Building on Windows](#building-on-windows)
  - [Third-Party Credits & Acknowledgments](#third-party-credits--acknowledgments)
- [License](#license)

---

## 1. Overview & Philosophy

While **Version 1** of the Layerfile format was a monolithic SQLite database with a renamed file extension, **Version 2** transitions to a standard **ZIP archive** containing structured, human-readable JSON files and optional high-performance columnar binary files. This architectural shift prioritizes:

* **Speed & Portability:** Can be parsed and written natively in Python using strictly standard library modules (`zipfile`, `json`, `array`, `struct`, `dataclasses`), requiring zero third-party dependencies or database drivers, or in C++11 via `libcpplayerfile`.
* **Scalability:** Standard layers use human-readable JSON files. For large point clouds (hundreds of thousands or millions of points), companion columnar binary files (`layers/<layer_id>_points.bin`) provide sub-millisecond memory-mapping and zero-overhead buffer loading.
* **Human Readability & Troubleshooting:** In the event of corruption or debugging, any user can rename a `.lyr` file to `.zip` (or run a standard `unzip` command) and inspect cleanly formatted text files in any basic text editor.

> [!NOTE]
> **Backwards-Compatibility Awareness:** Because both v1 and v2 share the `.lyr` extension, v2 drivers inspect the first 16 bytes of a file before opening it. If the `SQLite format 3` magic header is detected, the v2 driver gracefully rejects the file and instructs the user to use a v1 tool or migration script.

---

## 2. Archive Architecture

When extracted, a Layerfile v2 archive organizes its contents into a root manifest file (`in.txt`) and up to three virtual subdirectories corresponding to the three valid object types: `layers`, `stakes`, and `metadata`. Layers with high-density point clouds store their geometries in an adjacent binary points file (`<layer_id>_points.bin`).

```text
project_name.lyr (ZIP Archive)
├── in.txt
├── layers/
│   ├── utility_trench.json
│   ├── terrain_survey.json
│   └── terrain_survey_points.bin    <-- Optional companion binary points file
├── stakes/
│   ├── main_hub_a.json
│   └── temp_ref_01.json
└── metadata/
    ├── project_info.json
    ├── crs_details.json
    └── environment.json
```

### The Manifest (`in.txt`)

To be considered a valid Layerfile v2, the root of the `.lyr` archive **must** contain a file named `in.txt`. Despite the `.txt` file extension, its contents are strictly formatted as **JSON**.

`in.txt` serves two vital functions:
1. **Header Information:** Stores the human-readable `project_name`, the format `version` (`2`), and the last-modified Unix Epoch `timestamp`.
2. **Object Registry:** Acts as a complete inventory of every primary object inside the archive, mapping each object's unique ID to its internal file path within the ZIP bundle. Companion binary files can optionally be referenced under `"layer_binary_files"`.

> [!IMPORTANT]
> If an object file exists in the archive's folders but is not registered in `in.txt`, it is ignored by the driver. Conversely, if an object is listed in `in.txt` but the corresponding file is missing from the archive, the Layerfile is considered corrupted.

<details>
<summary><b>📄 View Example <code>in.txt</code></b> (Click to expand)</summary>

```json
{
    "project_name": "Highway 99 Utilities",
    "version": 2,
    "timestamp": 1708795200,
    "objects": {
        "layers": {
            "utility_trench": "layers/utility_trench.json",
            "terrain_survey": "layers/terrain_survey.json"
        },
        "stakes": {
            "main_hub_a": "stakes/main_hub_a.json",
            "temp_ref_01": "stakes/temp_ref_01.json"
        },
        "metadata": {
            "project_info": "metadata/project_info.json",
            "crs_details": "metadata/crs_details.json",
            "environment": "metadata/environment.json"
        }
    },
    "layer_binary_files": {
        "terrain_survey": "layers/terrain_survey_points.bin"
    }
}
```
</details>

---

## 3. Object Type 1: Stakes

A **Stake** represents an individual, discrete point marking a specific geographic location. Each stake is stored as its own JSON file inside the `stakes/` directory.

### Stake Types
A stake must be categorized as one of two types:
* `hub` — A primary control point or permanent anchor used as the point of reference for Layers.
* `reference` — A secondary, temporary, or informational marker.

### Stake Schema

| Field | Type | Required | Description |
| :--- | :--- | :---: | :--- |
| `latitude` | `Float` | ✅ | Decimal degrees (valid range: `-90.0` to `90.0`). |
| `longitude` | `Float` | ✅ | Decimal degrees (valid range: `-180.0` to `180.0`). |
| `elevation` | `Float` | ✅ | Elevation or altitude value (e.g., meters above sea level). |
| `stake_type` | `String` | ✅ | Must be either `"hub"` or `"reference"`. |
| `timestamp` | `Integer` | ✅ | Unix Epoch timestamp indicating when the stake was captured or created. |
| `name` | `String` \| `Null` | ❌ | A human-readable label for the stake. Defaults to `null`. |
| `notes` | `String` \| `Null` | ❌ | Freeform text notes regarding the stake or its physical location. Defaults to `null`. |
| `metadata` | `Object` | ❌ | A generic key-value dictionary for extensible information (e.g., GNSS equipment used, accuracy metrics, operator). Defaults to `{}`. |

<details>
<summary><b>📄 View Example Stake File (<code>stakes/main_hub_a.json</code>)</b> (Click to expand)</summary>

```json
{
    "latitude": 36.778259,
    "longitude": -119.417931,
    "elevation": 89.0,
    "stake_type": "hub",
    "timestamp": 1708791055,
    "name": "Main Control Hub A",
    "notes": "Brass cap in concrete monument near mile marker 42.",
    "metadata": {
        "equipment": "Trimble R12i",
        "serial_number": "SN-994821",
        "horizontal_accuracy_m": 0.008,
        "operator": "J. Doe"
    }
}
```
</details>

---

## 4. Object Type 2: Layers & Features

A **Layer** is a logical plane or grouping of spatial data anchored to a physical point of reference (a Stake). Each layer is saved as an individual JSON file in the `layers/` directory and contains multiple items known as **Features**.

### Relational Stake Rules
Every layer **must** be associated with a stake via its `stake_id` property. To maintain spatial and relational integrity across a project, Layerfile v2 enforces two rules regarding how layers and stakes interact:

> [!WARNING]
> **Rule 1: Hub Stake Auto-Promotion**  
> A layer's point of reference should be a `hub` stake. If a user selects a `reference` stake as a layer's point of reference, the driver **alerts the user**, automatically generates a new `hub` stake with identical coordinates and data (e.g., duplicating `ref_01` into `ref_01_hub`), and binds the layer to the newly promoted `hub` stake.

> [!CAUTION]
> **Rule 2: Deletion Protection Lock**  
> Once a stake is associated with a layer, **that stake cannot be deleted**. To delete the stake, the user must first remove the association by reassigning the layer to a different stake (or by generating a duplicate copy of the stake under a new ID and binding the layer to the copy).

### Layer Schema

| Field | Type | Required | Description |
| :--- | :--- | :---: | :--- |
| `stake_id` | `String` | ✅ | The ID of the `hub` stake acting as the point of reference for this layer. |
| `name` | `String` \| `Null` | ❌ | Human-readable name for the layer. Defaults to `null`. |
| `timestamp` | `Integer` | ✅ | Unix Epoch timestamp of when the layer was created or last modified. |
| `features` | `Object` | ✅ | A dictionary of Feature objects mapped by their unique `feature_id`. |
| `points_binary_file` | `String` \| `Null` | ❌ | Internal path to companion binary points file (e.g., `"layers/terrain_survey_points.bin"`). Only present when binary point storage is enabled for the layer. |
| `metadata` | `Object` | ❌ | Arbitrary key-value metadata describing the layer as a whole. Defaults to `{}`. |

---

### Features & Points

Features are the individual geometric or spatial items stored inside a layer's `features` dictionary.

#### Feature Categories
Every feature must belong to one of three vertical categories:
* `sub-surface` — Below ground grade
* `surface` — At ground grade
* `supra-surface` — Above ground grade

> [!TIP]
> **Category Composition Guideline (Warning vs. Enforcement):**  
> A layer can contain any combination of the three categories. However, as a best practice, any layer containing a `sub-surface` feature or a `supra-surface` feature should also contain a `surface` feature to serve as a ground-grade baseline. If a layer has `sub-surface` or `supra-surface` features without a corresponding `surface` feature, the driver will emit a non-fatal warning to the user, but will still allow the file to save.

#### Feature Types & Point Attributes
Every feature specifies a `feature_type`. Common types include `"line"` and `"point_cloud"`.

In JSON mode, each point in a feature is a flat `key:value` dictionary:
* **Required Attributes:** `latitude` and `longitude`.
* **Pre-defined Standard Attributes:** `elevation`, `HDOP`, `VDOP`, `PDOP`, and `timestamp`.
* **User-Defined Attributes:** Users may define any custom `key:value` attributes on a point (e.g., storing 3D design parameters, CAD model references, pipe diameters, intensity, or classification).

#### Feature Schema

| Field | Type | Required | Description |
| :--- | :--- | :---: | :--- |
| `category` | `String` | ✅ | Must be `"sub-surface"`, `"surface"`, or `"supra-surface"`. |
| `feature_type` | `String` | ✅ | The geometry or data type (e.g., `"line"`, `"point_cloud"`). |
| `points` | `Array<Object>` | ⚠️ | **Required in pure-JSON mode if `feature_type` is `"line"`.** An ordered array of point dictionaries containing at least `latitude` and `longitude`. Omitted when `binary_points` is used. |
| `binary_points` | `Object` | ⚠️ | **Required in binary points mode.** Contains block offsets and column metadata pointing into the companion `.bin` file. |
| `data` | `Object` | ❌ | Used to store feature-level properties or non-point generation data. Defaults to `{}`. |

<details>
<summary><b>📄 View Example Layer File in Pure-JSON Mode (<code>layers/utility_trench.json</code>)</b> (Click to expand)</summary>

```json
{
    "stake_id": "main_hub_a",
    "name": "Fiber Optic Utility Trench",
    "timestamp": 1708795000,
    "metadata": {
        "contractor": "Apex Excavation",
        "phase": "1A"
    },
    "features": {
        "surface_grade": {
            "category": "surface",
            "feature_type": "line",
            "points": [
                {
                    "latitude": 36.778259,
                    "longitude": -119.417931,
                    "elevation": 89.0
                },
                {
                    "latitude": 36.778500,
                    "longitude": -119.418100,
                    "elevation": 88.9
                }
            ],
            "data": {
                "surface_material": "asphalt"
            }
        },
        "fiber_conduit_A": {
            "category": "sub-surface",
            "feature_type": "line",
            "points": [
                {
                    "latitude": 36.778259,
                    "longitude": -119.417931,
                    "elevation": 87.2,
                    "HDOP": 0.7,
                    "VDOP": 1.1,
                    "cad_3d_ref": "conduit_4in_orange",
                    "bend_radius_m": 1.5
                },
                {
                    "latitude": 36.778500,
                    "longitude": -119.418100,
                    "elevation": 87.0,
                    "HDOP": 0.8,
                    "VDOP": 1.2,
                    "cad_3d_ref": "conduit_4in_orange"
                }
            ],
            "data": {
                "owner": "Metro Telecom"
            }
        }
    }
}
```
</details>

---

### Binary Point Cloud Extension (`LYRB`)

#### Why Binary Points?
Parsing hundreds of thousands or millions of points formatted as JSON text introduces severe memory overhead and CPU bottlenecks. To maintain native speed while retaining portability, Layerfile v2 supports the **Columnar Binary Point Extension (`LYRB`)**.

Points are saved to a companion file in the same directory: `layers/<layer_id>_points.bin`. This allows reading contiguous binary float/integer buffers directly into memory via `np.frombuffer()` or C++ `std::memcpy` in milliseconds with zero loss in precision.

#### Binary File Structure (`<layer_id>_points.bin`)
The binary companion file uses little-endian byte ordering throughout:

1. **Header (12 bytes):**
   * **Magic Bytes (4 bytes):** ASCII `"LYRB"` (`0x4C 0x59 0x52 0x42`)
   * **Format Version (4 bytes, `uint32_le`):** `1`
   * **Feature Block Count (4 bytes, `uint32_le`):** Number of feature point blocks stored in the file

2. **Columnar Feature Blocks:**
   Each feature's points are packed sequentially at the byte `offset` specified in the layer's JSON manifest. Each column in the block contains:
   * **Validity Flag (1 byte):** `0x00` if all values are non-null; `0x01` if preceded by a bit-packed validity mask (`ceil(count / 8)` bytes, 1 bit per row).
   * **Column Payload:**
     * `float64`: Contiguous 8-byte IEEE 754 doubles (`count * 8` bytes)
     * `int64`: Contiguous 8-byte signed integers (`count * 8` bytes)
     * `uint8`: Contiguous 1-byte unsigned values (`count` bytes)
     * `string` / `json`: Repeated sequence of `[length: uint32_le] [utf8_bytes...]`

#### Feature Binary Descriptor (`binary_points`)
When binary points are active, the feature omits the inline `"points"` array in `<layer_id>.json` and replaces it with a `"binary_points"` descriptor:

```json
{
    "category": "surface",
    "feature_type": "point_cloud",
    "binary_points": {
        "offset": 12,
        "count": 500000,
        "byte_length": 16000000,
        "columns": [
            {"name": "latitude", "type": "float64"},
            {"name": "longitude", "type": "float64"},
            {"name": "elevation", "type": "float64"},
            {"name": "intensity", "type": "int64"}
        ]
    },
    "data": {}
}
```

---

### Bidirectional Point Format Conversion (JSON ⇄ Binary)

Both the Python driver and the C++ library (`libcpplayerfile`) provide built-in functions to convert point clouds between pure-JSON and binary representation in both directions.

#### In Python:
```python
from layerfile import Layerfile

lf = Layerfile("survey.lyr")

# Convert a single layer's points
lf.convert_layer_to_binary("scan_01")   # Packs points into layers/scan_01_points.bin
lf.convert_layer_to_json("scan_02")     # Inlines points as JSON dictionaries

# Convert all layers across the entire project
lf.convert_all_layers_to_binary()
# lf.convert_all_layers_to_json()

# Conversions can also be called directly on a Layer instance
layer = lf.get_layer("scan_01")
layer.convert_to_json()

# Saving commits the conversions and removes stale companion files automatically
lf.save()
```

#### High-Speed Columnar Buffer API (Python):
```python
# Create 1,000,000 points without creating 1,000,000 Python dicts!
feat = Feature(category="surface", feature_type="point_cloud")
feat.set_columns(
    latitude=lat_array,    # list, array('d'), memoryview, or numpy.ndarray
    longitude=lon_array,
    extra_columns={
        "elevation": ("float64", elev_array),
        "intensity": ("int64", intensity_array)
    }
)
```

#### In C++11:
```cpp
#include "layerfile.hpp"

lyr::Layerfile lf("survey.lyr");

// Convert a single layer
lf.convert_layer_to_binary("scan_01");
lf.convert_layer_to_json("scan_02");

// Convert all layers
lf.convert_all_layers_to_binary();
// lf.convert_all_layers_to_json();

// Convert on a Layer instance
lyr::Layer& layer = lf.get_layer_mutable("scan_01");
layer.convert_to_binary();

lf.save();
```

---

## 5. Object Type 3: Metadata

**Metadata** objects are general-purpose JSON files stored inside the `metadata/` directory and registered under the `"metadata"` section of `in.txt`.

### Multiple Metadata Objects & Differentiation
A single Layerfile can contain **multiple Metadata objects**, each stored as its own JSON file (for example, `metadata/project_info.json`, `metadata/crs_details.json`, and `metadata/environment.json`). This allows users to cleanly separate different domains of project information rather than dumping everything into one massive file.

To ensure that different metadata files can always be differentiated—both programmatically and when inspected by a human—every Metadata object **must** include an `"object_name"` attribute at its root.

### Metadata Schema & Structure

| Field | Type | Required | Description |
| :--- | :--- | :---: | :--- |
| `object_name` | `String` | ✅ | A non-empty, human-readable name identifying the purpose or domain of this specific metadata file (e.g., `"Project & Client Details"` or `"Site Weather Conditions"`). |
| `<custom_key>` | `Any JSON Value` | ❌ | Arbitrary `key:value` pairs. Keys must be strings; values can be any valid JSON data type (`String`, `Number`, `Boolean`, `Array`, `Null`, or nested `Object`). |

<details>
<summary><b>📄 View Example Metadata File 1 (<code>metadata/project_info.json</code>)</b> (Click to expand)</summary>

```json
{
    "object_name": "Project & Client Details",
    "client": "Department of Transportation",
    "project_code": "DOT-2026-99",
    "lead_surveyor": "A. Bloss",
    "revisions": [
        "2026-02-20: Initial site calibration",
        "2026-02-24: Added fiber optic trench layer"
    ]
}
```
</details>

<details>
<summary><b>📄 View Example Metadata File 2 (<code>metadata/crs_details.json</code>)</b> (Click to expand)</summary>

```json
{
    "object_name": "Coordinate Reference System",
    "horizontal_crs": "EPSG:4326",
    "vertical_datum": "NAVD88",
    "geoid_model": "GEOID18",
    "units": "meters"
}
```
</details>

---

## 6. Validation & Rule Matrix

When implementing or troubleshooting a Layerfile v2 driver, the following validation matrix applies:

| Rule / Check | Severity | Driver Behavior |
| :--- | :---: | :--- |
| File header starts with `SQLite format 3` | 🔴 **Fatal Error** | Reject file as Layerfile v1; instruct user to migrate or use v1 driver. |
| Missing or corrupted `in.txt` | 🔴 **Fatal Error** | Reject archive as an invalid Layerfile v2. |
| File listed in `in.txt` is missing from ZIP | 🔴 **Fatal Error** | Raise integrity error. |
| Layer references `points_binary_file` missing from ZIP | 🔴 **Fatal Error** | Raise integrity error. |
| Binary points file missing `LYRB` magic or version unsupported | 🔴 **Fatal Error** | Reject binary points stream (`LayerfileError`). |
| Coordinates out of bounds (`lat` not in `-90..90` or `lon` not in `-180..180`) | 🔴 **Fatal Error** | Reject Stake, Feature Point, or Binary Column. |
| Metadata root is not a `key:value` JSON object or is missing `object_name` | 🔴 **Fatal Error** | Reject Metadata object (`MetadataValidationError`). |
| Deleting a Stake associated with a Layer | 🔴 **Fatal Error** | Block deletion (`StakeInUseError`) until the Layer is reassigned to another Stake. |
| Associating a `reference` Stake with a Layer | 🟡 **Warning / Auto-Action** | Emit warning, duplicate the `reference` Stake as a `hub` Stake, and bind Layer to the new `hub`. |
| Layer has `sub-surface` or `supra-surface` features, but no `surface` feature | 🟡 **Warning** | Emit a non-fatal `LayerfileUserWarning`, but allow the Layer to be saved. |

---

## 7. C++11 Driver (`libcpplayerfile`)

In addition to the native Python driver, Layerfile v2 provides **`libcpplayerfile`** (`layerfile.hpp` / `layerfile.cpp`), a C++11 shared/static library with full feature parity, binary point cloud support, and interoperability with the Python implementation.

### Dependencies
* **JSON Parsing (All Platforms):** [JsonCpp](https://github.com/open-source-parsers/jsoncpp) (`libjsoncpp`)
* **Compression / ZIP Backend:**
  * **Linux / POSIX:** Native system `zlib` (`-lz`)
  * **Windows (`_WIN32`):** [miniz](https://github.com/richgel999/miniz) (`miniz.h` / `miniz.c` compiled directly into the library)

### Building & Installing as a Shared Library on Linux

By default, the CMake configuration builds `libcpplayerfile.so` as a versioned shared library (`BUILD_SHARED_LIBS=ON`) and uses `GNUInstallDirs` to resolve standard multiarch paths (such as `/usr/local/lib/x86_64-linux-gnu/` and `/usr/local/include/` on Debian/Ubuntu).

1. **Install dependencies:**
   * **Debian / Ubuntu:**
     ```bash
     sudo apt-get update && sudo apt-get install build-essential cmake pkg-config libjsoncpp-dev zlib1g-dev
     ```
   * **Fedora / RHEL:**
     ```bash
     sudo dnf install gcc-c++ cmake pkgconf-pkg-config jsoncpp-devel zlib-devel
     ```

2. **Compile and install to standard system directories:**
   ```bash
   mkdir build && cd build
   cmake .. -DCMAKE_BUILD_TYPE=Release
   make -j$(nproc)
   sudo make install
   sudo ldconfig
   ```
   > **Note:** By default, `sudo make install` installs to `/usr/local/...`. If you are building a system package and want to install directly into `/usr/lib/<arch>-linux-gnu/` and `/usr/include/`, pass `-DCMAKE_INSTALL_PREFIX=/usr` to the `cmake` command. To build a static library (`libcpplayerfile.a`) instead, pass `-DBUILD_SHARED_LIBS=OFF`.

3. **Linking against `libcpplayerfile` in your application:**
   Once installed and registered with `ldconfig`, include `<layerfile.hpp>` and link with `-lcpplayerfile`:
   ```bash
   g++ -std=c++11 main.cpp $(pkg-config --cflags --libs jsoncpp) -lcpplayerfile -lz -o my_app
   ```

### Building on Windows

1. **Prepare dependencies:**
   * Install `jsoncpp` via [vcpkg](https://github.com/microsoft/vcpkg):
     ```powershell
     vcpkg install jsoncpp:x64-windows
     ```
   * Ensure `miniz.h` and `miniz.c` are placed in the root source directory alongside `layerfile.hpp` and `layerfile.cpp`.

2. **Build with CMake (Visual Studio / MSVC):**
   ```powershell
   mkdir build
   cd build
   cmake .. -DCMAKE_TOOLCHAIN_FILE="C:/path/to/vcpkg/scripts/buildsystems/vcpkg.cmake"
   cmake --build . --config Release
   ```

### Third-Party Credits & Acknowledgments
* **`miniz`**: The Windows build of `libcpplayerfile` utilizes [miniz](https://github.com/richgel999/miniz) by Rich Geldreich and contributors for ZIP archive reading and DEFLATE compression. `miniz` is licensed under the MIT License ([view `miniz` LICENSE](https://github.com/richgel999/miniz/blob/master/LICENSE)).
* **`JsonCpp`**: JSON serialization and parsing in `libcpplayerfile` is powered by [JsonCpp](https://github.com/open-source-parsers/jsoncpp), licensed under the MIT License / Public Domain.
* **`zlib`**: The Linux build of `libcpplayerfile` utilizes `zlib` by Jean-loup Gailly and Mark Adler.

---

## License

**Layerfile Format Specification:**  
Layerfile Format © 2026 by Alec Bloss is licensed under CC BY-SA 4.0. To view a copy of this license, visit https://creativecommons.org/licenses/by-sa/4.0/

**Python Driver (`layerfile.py`):**  
The Python driver for working with Layerfiles is © 2026 by Alec Bloss, and is licensed under the Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed with this file, you can obtain one at https://mozilla.org/MPL/2.0/.

**C++11 Driver (`libcpplayerfile`):**  
`libcpplayerfile` is © 2026 by Alec Bloss, and is licensed under the GNU Lesser General Public License v2.1 or later (`LGPL-2.1-or-later`). To view a copy of this license, visit https://www.gnu.org/licenses/old-licenses/lgpl-2.1.html.
```
