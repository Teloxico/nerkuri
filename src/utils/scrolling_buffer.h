/**
 * @file scrolling_buffer.h
 * @brief Fixed-capacity ring-buffer optimised for zero-copy ImPlot real-time charts.
 *
 * Stores (x, y) pairs in a circular buffer. ImPlot's offset parameter lets it
 * render directly from the ring without copying into a temporary ordered array.
 */

#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <vector>

struct ScrollingBuffer {
    int                MaxSize;
    int                Offset;
    std::vector<float> DataX;
    std::vector<float> DataY;

    explicit ScrollingBuffer(int max_size = 3600)
        : MaxSize(std::max(1, max_size)), Offset(0) {
        DataX.reserve(static_cast<size_t>(MaxSize));
        DataY.reserve(static_cast<size_t>(MaxSize));
    }

    void AddPoint(float x, float y) {
        if (static_cast<int>(DataX.size()) < MaxSize) {
            DataX.push_back(x);
            DataY.push_back(y);
        } else {
            DataX[static_cast<size_t>(Offset)] = x;
            DataY[static_cast<size_t>(Offset)] = y;
            Offset = (Offset + 1) % MaxSize;
        }
    }

    int  Size()     const { return static_cast<int>(DataX.size()); }
    int  Capacity() const { return MaxSize; }
    bool Empty()    const { return DataX.empty(); }

    void Erase() {
        DataX.clear();
        DataY.clear();
        Offset = 0;
    }

    /// @brief Return the latest Y value (or 0 if empty).
    float Back() const {
        if (DataY.empty()) return 0.0f;
        int idx = (Offset == 0) ? static_cast<int>(DataY.size()) - 1
                                : Offset - 1;
        return DataY[static_cast<size_t>(idx)];
    }

    /// @brief Return the latest X value (or 0 if empty).
    float LatestX() const {
        if (DataX.empty()) return 0.0f;
        int idx = (Offset == 0) ? static_cast<int>(DataX.size()) - 1
                                : Offset - 1;
        return DataX[static_cast<size_t>(idx)];
    }

    /// @brief Return the max Y value for points with X >= xMin.
    float MaxYInWindow(float xMin) const {
        float mx = 0.0f;
        bool found = false;
        const int n = Size();
        for (int i = 0; i < n; ++i) {
            if (DataX[static_cast<size_t>(i)] >= xMin) {
                float y = DataY[static_cast<size_t>(i)];
                if (!std::isfinite(y)) continue;
                if (!found || y > mx) {
                    mx = y;
                    found = true;
                }
            }
        }
        return mx;
    }

    /// @brief Return the min Y value for points with X >= xMin (0 if none).
    float MinYInWindow(float xMin) const {
        float mn = std::numeric_limits<float>::max();
        bool found = false;
        const int n = Size();
        for (int i = 0; i < n; ++i) {
            if (DataX[static_cast<size_t>(i)] >= xMin) {
                float y = DataY[static_cast<size_t>(i)];
                if (!std::isfinite(y)) continue;
                if (!found || y < mn) {
                    mn = y;
                    found = true;
                }
            }
        }
        return found ? mn : 0.0f;
    }

    /// @brief Return the mean Y value for points with X >= xMin (0 if none).
    float AvgYInWindow(float xMin) const {
        double sum = 0.0;
        int count = 0;
        const int n = Size();
        for (int i = 0; i < n; ++i) {
            if (DataX[static_cast<size_t>(i)] >= xMin) {
                sum += static_cast<double>(DataY[static_cast<size_t>(i)]);
                ++count;
            }
        }
        return count > 0 ? static_cast<float>(sum / count) : 0.0f;
    }
};
