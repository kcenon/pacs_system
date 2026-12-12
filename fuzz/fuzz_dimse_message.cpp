// Fuzz target for DICOM DIMSE message decoder
//
// Feeds arbitrary byte buffers split into command set + optional dataset
// into dimse_message::decode() to detect memory safety and UB issues when
// processing malformed DIMSE-C / DIMSE-N network messages.

#include <kcenon/pacs/encoding/transfer_syntax.h>
#include <kcenon/pacs/network/dimse/dimse_message.h>

#include <cstddef>
#include <cstdint>
#include <span>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    using namespace kcenon::pacs::encoding;
    using namespace kcenon::pacs::network::dimse;

    if (size < 2) {
        auto res = dimse_message::decode(
            {data, size}, {}, transfer_syntax::implicit_vr_little_endian);
        (void)res;
        return 0;
    }

    // Use first byte to select transfer syntax and command/dataset split point
    const bool use_explicit = (data[0] & 0x01) != 0;
    const size_t payload_size = size - 1;
    const size_t cmd_len = (static_cast<size_t>(data[0] >> 1) * payload_size) / 127;

    const std::span<const uint8_t> command_data(data + 1, cmd_len);
    const std::span<const uint8_t> dataset_data(data + 1 + cmd_len,
                                                payload_size - cmd_len);
    const auto& ts = use_explicit
                         ? transfer_syntax::explicit_vr_little_endian
                         : transfer_syntax::implicit_vr_little_endian;

    auto result = dimse_message::decode(command_data, dataset_data, ts);
    if (result.is_ok()) {
        const auto& msg = result.value();
        (void)msg.command();
        (void)msg.message_id();
        (void)msg.has_dataset();
    }

    return 0;
}
