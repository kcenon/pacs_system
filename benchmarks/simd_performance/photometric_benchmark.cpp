/**
 * @file photometric_benchmark.cpp
 * @brief Performance benchmarks for SIMD photometric conversions
 *
 * Measures the performance of photometric interpretation conversions:
 * - MONOCHROME1 <-> MONOCHROME2 inversion
 * - RGB <-> YCbCr color space conversion
 *
 * @see Issue #313 - Apply SIMD Optimization (Image Processing)
 */

#include "simd_benchmark_common.h"
#include "kcenon/pacs/encoding/simd/simd_photometric.h"

#include <iostream>
#include <string>
#include <vector>

using namespace kcenon::pacs::benchmark::simd;
using namespace kcenon::pacs::encoding::simd;

namespace {

void benchmark_invert_monochrome_8bit(size_t pixel_count,
                                      size_t iterations,
                                      std::vector<json_benchmark_entry>* json_out,
                                      const std::string& filter) {
    const std::string bench_name =
        "photometric_benchmark/8-bit Monochrome Inversion/" + std::to_string(pixel_count) + "px";
    if (json_out != nullptr && !should_run_benchmark(bench_name, filter)) {
        return;
    }

    if (json_out == nullptr) {
        std::cout << "\n=== 8-bit Monochrome Inversion ===\n";
        std::cout << "Pixel count: " << pixel_count << " (" << format_size(pixel_count) << ")\n";
    }

    auto src = generate_random_data(pixel_count);
    std::vector<uint8_t> dst(pixel_count);

    for (size_t i = 0; i < kWarmupIterations; ++i) {
        invert_monochrome_8bit(src.data(), dst.data(), pixel_count);
    }

    benchmark_stats stats;
    high_resolution_timer timer;

    for (size_t i = 0; i < iterations; ++i) {
        timer.start();
        invert_monochrome_8bit(src.data(), dst.data(), pixel_count);
        timer.stop();
        stats.record(static_cast<double>(timer.elapsed_ns().count()));
    }

    if (json_out != nullptr) {
        json_out->push_back({bench_name, stats.mean_ns(),
                             stats.throughput_bytes_per_sec(pixel_count), iterations});
        return;
    }

    std::cout << "  Mean time: " << format_duration(stats.mean_ns()) << "\n";
    std::cout << "  Stddev:    " << format_duration(stats.stddev_ns()) << "\n";
    std::cout << "  Min/Max:   " << format_duration(stats.min_ns) << " / "
              << format_duration(stats.max_ns) << "\n";
    std::cout << "  Throughput: " << format_throughput(stats.throughput_bytes_per_sec(pixel_count))
              << "\n";
}

void benchmark_invert_monochrome_16bit(size_t pixel_count,
                                       size_t iterations,
                                       std::vector<json_benchmark_entry>* json_out,
                                       const std::string& filter) {
    const std::string bench_name =
        "photometric_benchmark/16-bit Monochrome Inversion/" + std::to_string(pixel_count) + "px";
    if (json_out != nullptr && !should_run_benchmark(bench_name, filter)) {
        return;
    }

    if (json_out == nullptr) {
        std::cout << "\n=== 16-bit Monochrome Inversion ===\n";
        std::cout << "Pixel count: " << pixel_count << " (" << format_size(pixel_count * 2) << ")\n";
    }

    std::vector<uint16_t> src(pixel_count);
    std::vector<uint16_t> dst(pixel_count);

    std::mt19937 rng(42);
    std::uniform_int_distribution<uint16_t> dist(0, 4095);
    for (auto& pixel : src) {
        pixel = dist(rng);
    }

    const uint16_t max_value = 4095;

    for (size_t i = 0; i < kWarmupIterations; ++i) {
        invert_monochrome_16bit(src.data(), dst.data(), pixel_count, max_value);
    }

    benchmark_stats stats;
    high_resolution_timer timer;

    for (size_t i = 0; i < iterations; ++i) {
        timer.start();
        invert_monochrome_16bit(src.data(), dst.data(), pixel_count, max_value);
        timer.stop();
        stats.record(static_cast<double>(timer.elapsed_ns().count()));
    }

    if (json_out != nullptr) {
        json_out->push_back({bench_name, stats.mean_ns(),
                             stats.throughput_bytes_per_sec(pixel_count * 2), iterations});
        return;
    }

    std::cout << "  Mean time: " << format_duration(stats.mean_ns()) << "\n";
    std::cout << "  Stddev:    " << format_duration(stats.stddev_ns()) << "\n";
    std::cout << "  Min/Max:   " << format_duration(stats.min_ns) << " / "
              << format_duration(stats.max_ns) << "\n";
    std::cout << "  Throughput: " << format_throughput(stats.throughput_bytes_per_sec(pixel_count * 2))
              << "\n";
}

void benchmark_rgb_to_ycbcr(size_t pixel_count,
                            size_t iterations,
                            std::vector<json_benchmark_entry>* json_out,
                            const std::string& filter) {
    const std::string bench_name =
        "photometric_benchmark/RGB to YCbCr Conversion/" + std::to_string(pixel_count) + "px";
    if (json_out != nullptr && !should_run_benchmark(bench_name, filter)) {
        return;
    }

    if (json_out == nullptr) {
        std::cout << "\n=== RGB to YCbCr Conversion ===\n";
        std::cout << "Pixel count: " << pixel_count << " (" << format_size(pixel_count * 3) << ")\n";
    }

    auto src = generate_rgb_data(pixel_count);
    std::vector<uint8_t> dst(pixel_count * 3);

    for (size_t i = 0; i < kWarmupIterations; ++i) {
        rgb_to_ycbcr_8bit(src.data(), dst.data(), pixel_count);
    }

    benchmark_stats stats;
    high_resolution_timer timer;

    for (size_t i = 0; i < iterations; ++i) {
        timer.start();
        rgb_to_ycbcr_8bit(src.data(), dst.data(), pixel_count);
        timer.stop();
        stats.record(static_cast<double>(timer.elapsed_ns().count()));
    }

    if (json_out != nullptr) {
        json_out->push_back({bench_name, stats.mean_ns(),
                             stats.throughput_bytes_per_sec(pixel_count * 3), iterations});
        return;
    }

    std::cout << "  Mean time: " << format_duration(stats.mean_ns()) << "\n";
    std::cout << "  Stddev:    " << format_duration(stats.stddev_ns()) << "\n";
    std::cout << "  Min/Max:   " << format_duration(stats.min_ns) << " / "
              << format_duration(stats.max_ns) << "\n";
    std::cout << "  Throughput: " << format_throughput(stats.throughput_bytes_per_sec(pixel_count * 3))
              << "\n";
}

void benchmark_ycbcr_to_rgb(size_t pixel_count,
                            size_t iterations,
                            std::vector<json_benchmark_entry>* json_out,
                            const std::string& filter) {
    const std::string bench_name =
        "photometric_benchmark/YCbCr to RGB Conversion/" + std::to_string(pixel_count) + "px";
    if (json_out != nullptr && !should_run_benchmark(bench_name, filter)) {
        return;
    }

    if (json_out == nullptr) {
        std::cout << "\n=== YCbCr to RGB Conversion ===\n";
        std::cout << "Pixel count: " << pixel_count << " (" << format_size(pixel_count * 3) << ")\n";
    }

    auto rgb_src = generate_rgb_data(pixel_count);
    std::vector<uint8_t> ycbcr(pixel_count * 3);
    std::vector<uint8_t> dst(pixel_count * 3);

    rgb_to_ycbcr_8bit(rgb_src.data(), ycbcr.data(), pixel_count);

    for (size_t i = 0; i < kWarmupIterations; ++i) {
        ycbcr_to_rgb_8bit(ycbcr.data(), dst.data(), pixel_count);
    }

    benchmark_stats stats;
    high_resolution_timer timer;

    for (size_t i = 0; i < iterations; ++i) {
        timer.start();
        ycbcr_to_rgb_8bit(ycbcr.data(), dst.data(), pixel_count);
        timer.stop();
        stats.record(static_cast<double>(timer.elapsed_ns().count()));
    }

    if (json_out != nullptr) {
        json_out->push_back({bench_name, stats.mean_ns(),
                             stats.throughput_bytes_per_sec(pixel_count * 3), iterations});
        return;
    }

    std::cout << "  Mean time: " << format_duration(stats.mean_ns()) << "\n";
    std::cout << "  Stddev:    " << format_duration(stats.stddev_ns()) << "\n";
    std::cout << "  Min/Max:   " << format_duration(stats.min_ns) << " / "
              << format_duration(stats.max_ns) << "\n";
    std::cout << "  Throughput: " << format_throughput(stats.throughput_bytes_per_sec(pixel_count * 3))
              << "\n";
}

void benchmark_comparison_8bit_inversion(size_t pixel_count,
                                         size_t iterations,
                                         std::vector<json_benchmark_entry>* json_out,
                                         const std::string& filter) {
    const std::string bench_name =
        "photometric_benchmark/SIMD 8-bit Inversion/" + std::to_string(pixel_count) + "px";
    if (json_out != nullptr && !should_run_benchmark(bench_name, filter)) {
        return;
    }

    if (json_out == nullptr) {
        std::cout << "\n=== Scalar vs SIMD Comparison: 8-bit Inversion ===\n";
        std::cout << "Pixel count: " << pixel_count << "\n";
    }

    auto src = generate_random_data(pixel_count);
    std::vector<uint8_t> dst(pixel_count);

    benchmark_stats scalar_stats;
    high_resolution_timer timer;

    if (json_out == nullptr) {
        for (size_t i = 0; i < iterations; ++i) {
            timer.start();
            detail::invert_monochrome_8bit_scalar(src.data(), dst.data(), pixel_count);
            timer.stop();
            scalar_stats.record(static_cast<double>(timer.elapsed_ns().count()));
        }
    }

    benchmark_stats simd_stats;
    for (size_t i = 0; i < iterations; ++i) {
        timer.start();
        invert_monochrome_8bit(src.data(), dst.data(), pixel_count);
        timer.stop();
        simd_stats.record(static_cast<double>(timer.elapsed_ns().count()));
    }

    if (json_out != nullptr) {
        json_out->push_back({bench_name, simd_stats.mean_ns(),
                             simd_stats.throughput_bytes_per_sec(pixel_count), iterations});
        return;
    }

    double speedup = calculate_speedup(scalar_stats.mean_ns(), simd_stats.mean_ns());

    std::cout << "  Scalar:   " << format_duration(scalar_stats.mean_ns())
              << " (" << format_throughput(scalar_stats.throughput_bytes_per_sec(pixel_count)) << ")\n";
    std::cout << "  SIMD:     " << format_duration(simd_stats.mean_ns())
              << " (" << format_throughput(simd_stats.throughput_bytes_per_sec(pixel_count)) << ")\n";
    std::cout << "  Speedup:  " << format_speedup(speedup) << "\n";
}

void benchmark_comparison_rgb_ycbcr(size_t pixel_count,
                                      size_t iterations,
                                      std::vector<json_benchmark_entry>* json_out,
                                      const std::string& filter) {
    const std::string bench_name =
        "photometric_benchmark/SIMD RGB to YCbCr/" + std::to_string(pixel_count) + "px";
    if (json_out != nullptr && !should_run_benchmark(bench_name, filter)) {
        return;
    }

    if (json_out == nullptr) {
        std::cout << "\n=== Scalar vs SIMD Comparison: RGB to YCbCr ===\n";
        std::cout << "Pixel count: " << pixel_count << "\n";
    }

    auto src = generate_rgb_data(pixel_count);
    std::vector<uint8_t> dst(pixel_count * 3);

    benchmark_stats scalar_stats;
    high_resolution_timer timer;

    if (json_out == nullptr) {
        for (size_t i = 0; i < iterations; ++i) {
            timer.start();
            detail::rgb_to_ycbcr_8bit_scalar(src.data(), dst.data(), pixel_count);
            timer.stop();
            scalar_stats.record(static_cast<double>(timer.elapsed_ns().count()));
        }
    }

    benchmark_stats simd_stats;
    for (size_t i = 0; i < iterations; ++i) {
        timer.start();
        rgb_to_ycbcr_8bit(src.data(), dst.data(), pixel_count);
        timer.stop();
        simd_stats.record(static_cast<double>(timer.elapsed_ns().count()));
    }

    if (json_out != nullptr) {
        json_out->push_back({bench_name, simd_stats.mean_ns(),
                             simd_stats.throughput_bytes_per_sec(pixel_count * 3), iterations});
        return;
    }

    double speedup = calculate_speedup(scalar_stats.mean_ns(), simd_stats.mean_ns());

    std::cout << "  Scalar:   " << format_duration(scalar_stats.mean_ns())
              << " (" << format_throughput(scalar_stats.throughput_bytes_per_sec(pixel_count * 3)) << ")\n";
    std::cout << "  SIMD:     " << format_duration(simd_stats.mean_ns())
              << " (" << format_throughput(simd_stats.throughput_bytes_per_sec(pixel_count * 3)) << ")\n";
    std::cout << "  Speedup:  " << format_speedup(speedup) << "\n";
}

}  // namespace

int main(int argc, char** argv) {
    bool json_mode = false;
    std::string filter;
    for (int i = 1; i < argc; ++i) {
        const std::string arg(argv[i]);
        if (arg == "--json") {
            json_mode = true;
        } else if (arg.rfind("--benchmark_filter=", 0) == 0) {
            filter = arg.substr(19);
        } else if (arg == "--benchmark_filter" && i + 1 < argc) {
            filter = argv[++i];
        }
    }

    std::vector<json_benchmark_entry> json_entries;
    std::vector<json_benchmark_entry>* json_ptr = json_mode ? &json_entries : nullptr;

    if (!json_mode) {
        std::cout << "======================================\n";
        std::cout << "  Photometric Conversion Benchmark\n";
        std::cout << "======================================\n";
        std::cout << get_simd_features_string() << "\n";
    }

    constexpr size_t iterations = kBenchmarkIterations;

    const std::vector<size_t> image_sizes = {
        256 * 256,
        512 * 512,
        1024 * 1024,
        2048 * 2048,
    };

    for (size_t pixel_count : image_sizes) {
        if (!json_mode) {
            std::cout << "\n========================================\n";
            std::cout << "Image size: " << static_cast<size_t>(std::sqrt(pixel_count)) << "x"
                      << static_cast<size_t>(std::sqrt(pixel_count)) << "\n";
            std::cout << "========================================\n";
        }

        benchmark_invert_monochrome_8bit(pixel_count, iterations, json_ptr, filter);
        benchmark_invert_monochrome_16bit(pixel_count, iterations, json_ptr, filter);
        benchmark_rgb_to_ycbcr(pixel_count, iterations, json_ptr, filter);
        benchmark_ycbcr_to_rgb(pixel_count, iterations, json_ptr, filter);
    }

    if (!json_mode) {
        std::cout << "\n========================================\n";
        std::cout << "Scalar vs SIMD Comparison (1024x1024)\n";
        std::cout << "========================================\n";
    }

    benchmark_comparison_8bit_inversion(1024 * 1024, iterations, json_ptr, filter);
    benchmark_comparison_rgb_ycbcr(1024 * 1024, iterations, json_ptr, filter);

    if (json_mode) {
        write_json_report(std::cout, json_entries);
    }

    return 0;
}
