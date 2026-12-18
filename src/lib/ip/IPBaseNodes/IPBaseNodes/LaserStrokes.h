//
// Copyright (C) 2026 Autodesk, Inc. All Rights Reserved.
//
// SPDX-License-Identifier: Apache-2.0
//

#pragma once

#include <IPBaseNodes/PaintIPNode.h>
#include <TwkMath/Color.h>
#include <TwkMath/Vec2.h>
#include <chrono>
#include <memory>
#include <ostream>
#include <string>
#include <string_view>
#include <vector>

namespace IPCore
{
    class LocalLaser : public PaintIPNode::LocalPolyLine
    {
    public:
        using Clock = std::chrono::steady_clock;

        LocalLaser(std::string laserId, StrokeParameters parameters, std::chrono::milliseconds holdDuration,
                   std::chrono::milliseconds fadeDuration, Clock::time_point startTime);

        const std::string& id() const { return m_id; }

        void addPoints(const std::vector<TwkMath::Vec2f>& newPoints, const std::vector<float>& newWidths, Clock::time_point now);
        void end(Clock::time_point now);

        bool isFaded(Clock::time_point now) const;

        TwkMath::Col4f effectiveColor(const TwkMath::Col4f& color) const override;
        void hash(std::ostream& ostream) const override;

    private:
        bool isEnded(Clock::time_point now) const;
        float fade(Clock::time_point now) const;

        std::string m_id;
        StrokeParameters m_parameters;
        std::vector<TwkMath::Vec2f> m_points;
        std::vector<float> m_widths;
        std::chrono::milliseconds m_holdDuration;
        std::chrono::milliseconds m_fadeDuration;
        Clock::time_point m_endTime;
    };

    class LaserStrokes
    {
    public:
        using Clock = LocalLaser::Clock;

        void start(std::string laserId, StrokeParameters parameters, std::chrono::milliseconds holdDuration,
                   std::chrono::milliseconds fadeDuration, Clock::time_point now);
        void addPoints(std::string_view laserId, const std::vector<TwkMath::Vec2f>& points, const std::vector<float>& widths,
                       Clock::time_point now);
        void end(std::string_view laserId, Clock::time_point now);

        const std::vector<std::shared_ptr<LocalLaser>>& strokes(Clock::time_point now);

    private:
        LocalLaser* find(std::string_view laserId);
        void removeFadedStrokes(Clock::time_point now);

        std::vector<std::shared_ptr<LocalLaser>> m_strokes;
    };
} // namespace IPCore
