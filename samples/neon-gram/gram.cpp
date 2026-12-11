#include <arm_neon.h>
#include <cmath>
#include <cstddef>
#include <iostream>
#include <thread>
#include <vector>

constexpr std::size_t channels = 129, width = 515, workers = 4;

float dot(const float* a, const float* b) {
    auto sum = vdupq_n_f32(0);
    std::size_t k = 0;
    for (; k + 4 <= width; k += 4)
        sum = vfmaq_f32(sum, vld1q_f32(a + k), vld1q_f32(b + k));
    float value = vaddvq_f32(sum);
    for (; k < width; ++k) value += a[k] * b[k];
    return value;
}

double dot(const double* a, const double* b) {
    auto sum = vdupq_n_f64(0);
    std::size_t k = 0;
    for (; k + 2 <= width; k += 2)
        sum = vfmaq_f64(sum, vld1q_f64(a + k), vld1q_f64(b + k));
    double value = vaddvq_f64(sum);
    for (; k < width; ++k) value += a[k] * b[k];
    return value;
}

template<class T>
std::vector<T> gram(const std::vector<T>& x) {
    std::vector<T> result(channels * channels);
    std::vector<std::thread> threads;
    for (std::size_t w = 0; w < workers; ++w) {
        threads.emplace_back([&, w] {
            for (auto r = channels * w / workers; r < channels * (w + 1) / workers; ++r)
                for (std::size_t c = 0; c < channels; ++c)
                    result[r * channels + c] = dot(&x[r * width], &x[c * width]);
        });
    }
    for (auto& t : threads) t.join();
    return result;
}

int main() {
    std::vector<float> x(channels * width);
    for (std::size_t r = 0; r < channels; ++r)
        for (std::size_t k = 0; k < width; ++k) {
            const int code = int((7919 * r + 1049 * k + 131 * r * k) % 65521 % 61) - 30;
            x[r * width + k] = code / 8.0f;
        }

    auto g = gram(x);
    auto gd = gram(std::vector<double>(x.begin(), x.end()));
    for (std::size_t i = 0; i < g.size(); ++i) {
        const double scaled = gd[i] * 64;
        if (g[i] != gd[i] || !std::isfinite(scaled) || std::abs(scaled) > width * 900 ||
            std::trunc(scaled) != scaled) return 1;
        std::cout << static_cast<int>(scaled) << '\n';
    }
}
