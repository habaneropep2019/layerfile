#include <iostream>
#include "layerfile.hpp"

int main() {
    try {
        lyr::Layerfile lf("jsoncpp_survey.lyr", "Highway 99 Overpass");

        // 1. Create a Reference Stake with Json::Value equipment metadata
        Json::Value equip_meta(Json::objectValue);
        equip_meta["equipment"] = "Trimble R12i";
        equip_meta["horizontal_accuracy_m"] = 0.008;

        lyr::Stake ref_stake(36.778259, -119.417931, 89.0, "reference",
                             "Temp Marker 1", "Near north abutment", equip_meta);
        lf.add_stake("ref_01", ref_stake);

        // 2. Build a Layer with a Sub-Surface and Surface Feature
        lyr::Layer trench_layer("ref_01", "Fiber Optic Trench");

        lyr::Feature conduit("sub-surface", "line");

        Json::Value pt1_attrs(Json::objectValue);
        pt1_attrs["elevation"] = 87.2;
        pt1_attrs["HDOP"] = 0.7;
        pt1_attrs["VDOP"] = 1.1;
        pt1_attrs["cad_model"] = "conduit_4in_orange";
        conduit.add_point(36.778259, -119.417931, pt1_attrs);

        Json::Value pt2_attrs(Json::objectValue);
        pt2_attrs["elevation"] = 87.0;
        pt2_attrs["HDOP"] = 0.8;
        pt2_attrs["VDOP"] = 1.2;
        pt2_attrs["cad_model"] = "conduit_4in_orange";
        conduit.add_point(36.778500, -119.418100, pt2_attrs);

        std::cout << "--- Adding sub-surface feature (Expect Warning) ---" << std::endl;
        trench_layer.add_feature("fiber_conduit_A", conduit);

        lyr::Feature grade("surface", "line");
        Json::Value grade_attrs(Json::objectValue);
        grade_attrs["elevation"] = 89.0;
        grade.add_point(36.778259, -119.417931, grade_attrs);
        trench_layer.add_feature("surface_grade", grade);

        // 3. Add Layer (Triggers Reference -> Hub Stake Auto-Promotion)
        std::cout << "\n--- Adding layer bound to reference stake ---" << std::endl;
        lf.add_layer("fiber_layer", trench_layer);

        // 4. Add Multiple Metadata Objects
        lyr::Metadata client_meta("Project & Client Details");
        client_meta["client"] = "California DOT";
        client_meta["project_code"] = "CAL-2026-99";
        lf.add_metadata("meta_client", client_meta);

        lyr::Metadata crs_meta("Coordinate Reference System");
        crs_meta["epsg"] = "EPSG:4326";
        crs_meta["vertical_datum"] = "NAVD88";
        lf.add_metadata("meta_crs", crs_meta);

        // 5. Save and Reload
        lf.save();
        std::cout << "\nSaved 'jsoncpp_survey.lyr' successfully!" << std::endl;

        lyr::Layerfile loaded("jsoncpp_survey.lyr");
        std::cout << "Reloaded Project: " << loaded.project_name() << std::endl;
        std::cout << "Client from Metadata: "
        << loaded.get_metadata("meta_client").get("client").asString() << std::endl;

    } catch (const std::exception& e) {
        std::cerr << "Error: " << e.what() << std::endl;
        return 1;
    }
    return 0;
}
