/**
 * @file windowing_benchmark.cpp
 * @brief Performance benchmarks for SIMD window/level operations
 *
 * Measures the performance of window/level (VOI LUT) transformations:
 * - 8-bit grayscale window/level
 * - 16-bit grayscale window/level
 * - LUT-based optimization comparison
 *
 * @see Issue #313 - Apply SIMD Optimization (Image Processing)
 */

#include "simd_benchmark_common.h"
#include "kcenon/pacs/encoding/simd/simd_windowing.h"

#include <iostream>
#include <string>
#include <vector>

using namespace kcenon::pacs::benchmark::simd;
using namespace kcenon::pacs::encoding::simd;

namespace {

void benchmark_window_level_8bit(size_t pixel_count,
                                 size_t iterations,
                                 std::vector<json_benchmark_entry>* json_out,
                                 const std::string& filter) {
    const std::string bench_name =
        "windowing_benchmark/8-bit Window/Level/" + std::to_string(pixel_count) + "px";
    if (json_out != nullptr && !should_run_benchmark(bench_name, filter)) {
        return;
    }

    if (json_out == nullptr) {
        std::cout << "\n=== 8-bit Window/Level ===\n";
        std::cout << "Pixel count: " << pixel_count << " (" << format_size(pixel_count) << ")\n";
    }

    auto src = generate_random_data(pixel_count);
    std::vector<uint8_t> dst(pixel_count);

    window_level_params params(128.0, 256.0, false);

    for (size_t i = 0; i < kWarmupIterations; ++i) {
        apply_window_level_8bit(src.data(), dst.data(), pixel_count, params);
    }

    benchmark_stats stats;
    high_resolution_timer timer;

    for (size_t i = 0; i < iterations; ++i) {
        timer.start();
        apply_window_level_8bit(src.data(), dst.data(), pixel_count, params);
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

void benchmark_window_level_16bit(size_t pixel_count,
                                  size_t iterations,
                                  std::vector<json_benchmark_entry>* json_out,
                                  const std::string& filter) {
    const std::string bench_name =
        "windowing_benchmark/16-bit Window/Level (Unsigned)/" + std::to_string(pixel_count) + "px";
    if (json_out != nullptr && !should_run_benchmark(bench_name, filter)) {
        return;
    }

    if (json_out == nullptr) {
        std::cout << "\n=== 16-bit Window/Level (Unsigned) ===\n";
        std::cout << "Pixel count: " << pixel_count << " (" << format_size(pixel_count * 2) << ")\n";
    }

    std::vector<uint16_t> src(pixel_count);
    std::vector<uint8_t> dst(pixel_count);

    std::mt19937 rng(42);
    std::uniform_int_distribution<uint16_t> dist(0, 4095);
    for (auto& pixel : src) {
        pixel = dist(rng);
    }

    window_level_params params(2048.0, 4096.0, false);

    for (size_t i = 0; i < kWarmupIterations; ++i) {
        apply_window_level_16bit(src.data(), dst.data(), pixel_count, params);
    }

    benchmark_stats stats;
    high_resolution_timer timer;

    for (size_t i = 0; i < iterations; ++i) {
        timer.start();
        apply_window_level_16bit(src.data(), dst.data(), pixel_count, params);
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

void benchmark_window_level_16bit_signed(size_t pixel_count,
                                         size_t iterations,
                                         std::vector<json_benchmark_entry>* json_out,
                                         const std::string& filter) {
    const std::string bench_name =
        "windowing_benchmark/16-bit Window/Level (Signed - CT)/" + std::to_string(pixel_count) + "px";
    if (json_out != nullptr && !should_run_benchmark(bench_name, filter)) {
        return;
    }

    if (json_out == nullptr) {
        std::cout << "\n=== 16-bit Window/Level (Signed - CT) ===\n";
        std::cout << "Pixel count: " << pixel_count << " (" << format_size(pixel_count * 2) << ")\n";
    }

    std::vector<int16_t> src(pixel_count);
    std::vector<uint8_t> dst(pixel_count);

    std::mt19937 rng(42);
    std::uniform_int_distribution<int16_t> dist(-1024, 3071);
    for (auto& pixel : src) {
        pixel = dist(rng);
    }

    window_level_params params(40.0, 400.0, false);

    for (size_t i = 0; i < kWarmupIterations; ++i) {
        apply_window_level_16bit_signed(src.data(), dst.data(), pixel_count, params);
    }

    benchmark_stats stats;
    high_resolution_timer timer;

    for (size_t i = 0; i < iterations; ++i) {
        timer.start();
        apply_window_level_16bit_signed(src.data(), dst.data(), pixel_count, params);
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

void benchmark_lut_vs_direct_8bit(size_t pixel_count,
                                  size_t iterations,
                                  std::vector<json_benchmark_entry>* json_out,
                                  const std::string& filter) {
    const std::string bench_name =
        "windowing_benchmark/LUT 8-bit Window/Level/" + std::to_string(pixel_count) + "px";
    if (json_out != nullptr && !should_run_benchmark(bench_name, filter)) {
        return;
    }

    if (json_out == nullptr) {
        std::cout << "\n=== LUT vs Direct: 8-bit Window/Level ===\n";
        std::cout << "Pixel count: " << pixel_count << "\n";
    }

    auto src = generate_random_data(pixel_count);
    std::vector<uint8_t> dst(pixel_count);

    window_level_params params(128.0, 200.0, false);
    auto lut = window_level_lut::create_8bit(params);

    benchmark_stats direct_stats;
    high_resolution_timer timer;

    if (json_out == nullptr) {
        for (size_t i = 0; i < iterations; ++i) {
            timer.start();
            apply_window_level_8bit(src.data(), dst.data(), pixel_count, params);
            timer.stop();
            direct_stats.record(static_cast<double>(timer.elapsed_ns().count()));
        }
    }

    benchmark_stats lut_stats;
    for (size_t i = 0; i < iterations; ++i) {
        timer.start();
        lut.apply_8bit(src.data(), dst.data(), pixel_count);
        timer.stop();
        lut_stats.record(static_cast<double>(timer.elapsed_ns().count()));
    }

    if (json_out != nullptr) {
        json_out->push_back({bench_name, lut_stats.mean_ns(),
                             lut_stats.throughput_bytes_per_sec(pixel_count), iterations});
        return;
    }

    double speedup = calculate_speedup(direct_stats.mean_ns(), lut_stats.mean_ns());

    std::cout << "  Direct: " << format_duration(direct_stats.mean_ns())
              << " (" << format_throughput(direct_stats.throughput_bytes_per_sec(pixel_count)) << ")\n";
    std::cout << "  LUT:    " << format_duration(lut_stats.mean_ns())
              << " (" << format_throughput(lut_stats.throughput_bytes_per_sec(pixel_count)) << ")\n";
    std::cout << "  LUT Speedup: " << format_speedup(speedup) << "\n";
}

void benchmark_comparison_8bit(size_t pixel_count,
                               size_t iterations,
                               std::vector<json_benchmark_entry>* json_out,
                               const std::string& filter) {
    const std::string bench_name =
        "windowing_benchmark/SIMD 8-bit Window/Level/" + std::to_string(pixel_count) + "px";
    if (json_out != nullptr && !should_run_benchmark(bench_name, filter)) {
        return;
    }

    if (json_out == nullptr) {
        std::cout << "\n=== Scalar vs SIMD: 8-bit Window/Level ===\n";
        std::cout << "Pixel count: " << pixel_count << "\n";
    }

    auto src = generate_random_data(pixel_count);
    std::vector<uint8_t> dst(pixel_count);

    window_level_params params(128.0, 200.0, false);

    benchmark_stats scalar_stats;
    high_resolution_timer timer;

    if (json_out == nullptr) {
        for (size_t i = 0; i < iterations; ++i) {
            timer.start();
            detail::apply_window_level_8bit_scalar(src.data(), dst.data(), pixel_count, params);
            timer.stop();
            scalar_stats.record(static_cast<double>(timer.elapsed_ns().count()));
        }
    }

    benchmark_stats simd_stats;
    for (size_t i = 0; i < iterations; ++i) {
        timer.start();
        apply_window_level_8bit(src.data(), dst.data(), pixel_count, params);
        timer.stop();
        simd_stats.record(static_cast<double>(timer.elapsed_ns().count()));
    }

    if (json_out != nullptr) {
        json_out->push_back({bench_name, simd_stats.mean_ns(),
                             simd_stats.throughput_bytes_per_sec(pixel_count), iterations});
        return;
    }

    double speedup = calculate_speedup(scalar_stats.mean_ns(), simd_stats.mean_ns());

    std::cout << "  Scalar:  " << format_duration(scalar_stats.mean_ns())
              << " (" << format_throughput(scalar_stats.throughput_bytes_per_sec(pixel_count)) << ")\n";
    std::cout << "  SIMD:    " << format_duration(simd_stats.mean_ns())
              << " (" << format_throughput(simd_stats.throughput_bytes_per_sec(pixel_count)) << ")\n";
    std::cout << "  Speedup: " << format_speedup(speedup) << "\n";
}

void benchmark_comparison_16bit_signed(size_t pixel_count,
                                       size_t iterations,
                                       std::vector<json_benchmark_entry>* json_out,
                                       const std::string& filter) {
    const std::string bench_name =
        "windowing_benchmark/SIMD 16-bit Signed Window/Level/" + std::to_string(pixel_count) + "px";
    if (json_out != nullptr && !should_run_benchmark(bench_name, filter)) {
        return;
    }

    if (json_out == nullptr) {
        std::cout << "\n=== Scalar vs SIMD: 16-bit Signed Window/Level ===\n";
        std::cout << "Pixel count: " << pixel_count << "\n";
    }

    std::vector<int16_t> src(pixel_count);
    std::vector<uint8_t> dst(pixel_count);

    std::mt19937 rng(42);
    std::uniform_int_distribution<int16_t> dist(-1024, 3071);
    for (auto& pixel : src) {
        pixel = dist(rng);
    }

    window_level_params params(40.0, 400.0, false);

    benchmark_stats scalar_stats;
    high_resolution_timer timer;

    if (json_out == nullptr) {
        for (size_t i = 0; i < iterations; ++i) {
            timer.start();
            detail::apply_window_level_16bit_signed_scalar(src.data(), dst.data(), pixel_count, params);
            timer.stop();
            scalar_stats.record(static_cast<double>(timer.elapsed_ns().count()));
        }
    }

    benchmark_stats simd_stats;
    for (size_t i = 0; i < iterations; ++i) {
        timer.start();
        apply_window_level_16bit_signed(src.data(), dst.data(), pixel_count, params);
        timer.stop();
        simd_stats.record(static_cast<double>(timer.elapsed_ns().count()));
    }

    if (json_out != nullptr) {
        json_out->push_back({bench_name, simd_stats.mean_ns(),
                             simd_stats.throughput_bytes_per_sec(pixel_count * 2), iterations});
        return;
    }

    double speedup = calculate_speedup(scalar_stats.mean_ns(), simd_stats.mean_ns());

    std::cout << "  Scalar:  " << format_duration(scalar_stats.mean_ns())
              << " (" << format_throughput(scalar_stats.throughput_bytes_per_sec(pixel_count * 2)) << ")\n";
    std::cout << "  SIMD:    " << format_duration(simd_stats.mean_ns())
              << " (" << format_throughput(simd_stats.throughput_bytes_per_sec(pixel_count * 2)) << ")\n";
    std::cout << "  Speedup: " << format_speedup(speedup) << "\n";
}

void benchmark_inversion_mode(size_t pixel_count,
                              size_t iterations,
                              std::vector<json_benchmark_entry>* json_out,
                              const std::string& filter) {
    const std::string bench_name =
        "windowing_benchmark/Window/Level Inverted (MONOCHROME1)/" + std::to_string(pixel_count) + "px";
    if (json_out != nullptr && !should_run_benchmark(bench_name, filter)) {
        return;
    }

    if (json_out == nullptr) {
        std::cout << "\n=== Window/Level with Inversion (MONOCHROME1) ===\n";
        std::cout << "Pixel count: " << pixel_count << "\n";
    }

    auto src = generate_random_data(pixel_count);
    std::vector<uint8_t> dst_normal(pixel_count);
    std::vector<uint8_t> dst_inverted(pixel_count);

    window_level_params params_normal(128.0, 200.0, false);
    window_level_params params_inverted(128.0, 200.0, true);

    benchmark_stats normal_stats;
    high_resolution_timer timer;

    if (json_out == nullptr) {
        for (size_t i = 0; i < iterations; ++i) {
            timer.start();
            apply_window_level_8bit(src.data(), dst_normal.data(), pixel_count, params_normal);
            timer.stop();
            normal_stats.record(static_cast<double>(timer.elapsed_ns().count()));
        }
    }

    benchmark_stats inverted_stats;
    for (size_t i = 0; i < iterations; ++i) {
        timer.start();
        apply_window_level_8bit(src.data(), dst_inverted.data(), pixel_count, params_inverted);
        timer.stop();
        inverted_stats.record(static_cast<double>(timer.elapsed_ns().count()));
    }

    if (json_out != nullptr) {
        json_out->push_back({bench_name, inverted_stats.mean_ns(),
                             inverted_stats.throughput_bytes_per_sec(pixel_count), iterations});
        return;
    }

    std::cout << "  Normal:   " << format_duration(normal_stats.mean_ns())
              << " (" << format_throughput(normal_stats.throughput_bytes_per_sec(pixel_count)) << ")\n";
    std::cout << "  Inverted: " << format_duration(inverted_stats.mean_ns())
              << " (" << format_throughput(inverted_stats.throughput_bytes_per_sec(pixel_count)) << ")\n";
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
        std::cout << "  Window/Level Benchmark\n";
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

        benchmark_window_level_8bit(pixel_count, iterations, json_ptr, filter);
        benchmark_window_level_16bit(pixel_count, iterations, json_ptr, filter);
        benchmark_window_level_16bit_signed(pixel_count, iterations, json_ptr, filter);
    }

    if (!json_mode) {
        std::cout << "\n========================================\n";
        std::cout << "Optimization Comparisons (1024x1024)\n";
        std::cout << "========================================\n";
    }

    benchmark_comparison_8bit(1024 * 1024, iterations, json_ptr, filter);
    benchmark_comparison_16bit_signed(1024 * 1024, iterations, json_ptr, filter);
    benchmark_lut_vs_direct_8bit(1024 * 1024, iterations, json_ptr, filter);
    benchmark_inversion_mode(1024 * 1024, iterations, json_ptr, filter);

    if (json_mode) {
        write_json_report(std::cout, json_entries);
    }

    return 0;
}
