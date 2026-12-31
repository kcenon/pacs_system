// Minimal downstream-consumer source for the pacs_system v1.0 CMake export
// regression test. Includes a public pacs_core header so the test exercises
// both the include search path published by pacs_system::pacs_system and the
// link line for at least one component of the aggregate target.

#include <kcenon/pacs/core/dicom_dataset.h>
#include <kcenon/pacs/core/dicom_file.h>
#include <kcenon/pacs/core/dicom_tag.h>
#include <kcenon/pacs/core/dicom_tag_constants.h>
#include <kcenon/pacs/encoding/transfer_syntax.h>
#include <kcenon/pacs/encoding/vr_type.h>

#include <filesystem>
#include <iostream>

int main() {
    // Constructing a DICOM tag exercises one of the simplest pacs_core
    // entry points without dragging in any optional component. If the
    // include path or link order from pacs_system::pacs_system is wrong,
    // this translation unit will fail to compile or link.
    kcenon::pacs::core::dicom_tag tag(0x0010, 0x0010);

    // Exercise Part 10 DICOM serialization and round-trip parsing through the
    // installed package so build/install validation also confirms runtime behavior.
    kcenon::pacs::core::dicom_dataset ds;
    ds.set_string(kcenon::pacs::core::tags::patient_name,
                  kcenon::pacs::encoding::vr_type::PN, "CONSUMER^TEST");
    ds.set_string(kcenon::pacs::core::tags::patient_id,
                  kcenon::pacs::encoding::vr_type::LO, "CONS-1327");
    ds.set_string(kcenon::pacs::core::tags::modality,
                  kcenon::pacs::encoding::vr_type::CS, "OT");
    ds.set_string(kcenon::pacs::core::tags::sop_class_uid,
                  kcenon::pacs::encoding::vr_type::UI, "1.2.840.10008.5.1.4.1.1.7");
    ds.set_string(kcenon::pacs::core::tags::sop_instance_uid,
                  kcenon::pacs::encoding::vr_type::UI, "1.2.826.0.1.3680043.9.9999.1327.1");
    ds.set_string(kcenon::pacs::core::tags::study_instance_uid,
                  kcenon::pacs::encoding::vr_type::UI, "1.2.826.0.1.3680043.9.9999.1327.2");
    ds.set_string(kcenon::pacs::core::tags::series_instance_uid,
                  kcenon::pacs::encoding::vr_type::UI, "1.2.826.0.1.3680043.9.9999.1327.3");

    const auto file = kcenon::pacs::core::dicom_file::create(
        std::move(ds), kcenon::pacs::encoding::transfer_syntax::explicit_vr_little_endian);
    const auto temp_path =
        std::filesystem::temp_directory_path() / "pacs_cmake_consumer_1327.dcm";
    std::error_code ec;
    std::filesystem::remove(temp_path, ec);

    const auto saved = file.save(temp_path);
    if (saved.is_err()) {
        std::cerr << "consumer failed to save DICOM file: " << saved.error().message << "\n";
        return 1;
    }

    auto opened = kcenon::pacs::core::dicom_file::open(temp_path);
    std::filesystem::remove(temp_path, ec);
    if (opened.is_err()) {
        std::cerr << "consumer failed to open DICOM file: " << opened.error().message << "\n";
        return 1;
    }

    const auto& rt = opened.value();
    if (rt.dataset().get_string(kcenon::pacs::core::tags::patient_name) != "CONSUMER^TEST" ||
        rt.dataset().get_string(kcenon::pacs::core::tags::patient_id) != "CONS-1327" ||
        rt.sop_instance_uid() != "1.2.826.0.1.3680043.9.9999.1327.1" ||
        rt.transfer_syntax().uid() !=
            kcenon::pacs::encoding::transfer_syntax::explicit_vr_little_endian.uid()) {
        std::cerr << "consumer DICOM round-trip mismatch\n";
        return 1;
    }

    std::cout << "pacs_system v1.0 consumer OK ("
              << "tag=" << std::hex << tag.group()
              << "," << tag.element() << ", roundtrip=verified)"
              << std::endl;
    return 0;
}
