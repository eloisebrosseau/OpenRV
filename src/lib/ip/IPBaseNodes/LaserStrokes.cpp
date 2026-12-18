//
// Copyright (C) 2026 Autodesk, Inc. All Rights Reserved.
//
// SPDX-License-Identifier: Apache-2.0
//

#include <IPBaseNodes/LaserStrokes.h>
#include <algorithm>
#include <chrono>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace IPCore
{
    namespace
    {
        constexpr std::chrono::milliseconds laserInactivityTimeout{5000};

        auto hasId(std::string_view laserId)
        {
            return [laserId](const std::shared_ptr<LocalLaser>& laser) { return laser->id() == laserId; };
        }
    } // namespace

    LocalLaser::LocalLaser(std::string laserId, StrokeParameters parameters, std::chrono::milliseconds holdDuration,
                           std::chrono::milliseconds fadeDuration, Clock::time_point startTime)
        : m_id(std::move(laserId))
        , m_parameters(std::move(parameters))
        , m_holdDuration(holdDuration)
        , m_fadeDuration(fadeDuration)
        , m_endTime(startTime + laserInactivityTimeout)
    {
    }

    void LocalLaser::addPoints(const std::vector<TwkMath::Vec2f>& newPoints, const std::vector<float>& newWidths, Clock::time_point now)
    {
        const size_t newPointCount = std::min(newPoints.size(), newWidths.size());

        if (newPointCount == 0 || isEnded(now))
        {
            return;
        }

        m_endTime = now + laserInactivityTimeout;

        for (size_t i = 0; i < newPointCount; i++)
        {
            const bool isDuplicate = !m_points.empty() && m_points.back() == newPoints[i] && m_widths.back() == newWidths[i];

            if (!isDuplicate)
            {
                m_points.push_back(newPoints[i]);
                m_widths.push_back(newWidths[i]);
            }
        }

        update(m_parameters, m_points, m_widths);
    }

    void LocalLaser::end(Clock::time_point now) { m_endTime = std::min(m_endTime, now); }

    bool LocalLaser::isFaded(Clock::time_point now) const { return fade(now) <= 0.0f; }

    TwkMath::Col4f LocalLaser::effectiveColor(const TwkMath::Col4f& color) const
    {
        return {color.x, color.y, color.z, color.w * fade(Clock::now())};
    }

    void LocalLaser::hash(std::ostream& ostream) const
    {
        LocalPolyLine::hash(ostream);
        ostream << "f" << fade(Clock::now());
    }

    bool LocalLaser::isEnded(Clock::time_point now) const { return now >= m_endTime; }

    float LocalLaser::fade(Clock::time_point now) const
    {
        const Clock::time_point fadeStartTime = m_endTime + m_holdDuration;

        if (now < fadeStartTime)
        {
            return 1.0f;
        }

        if (m_fadeDuration.count() <= 0)
        {
            return 0.0f;
        }

        const std::chrono::duration<float> elapsed = now - fadeStartTime;
        const std::chrono::duration<float> duration = m_fadeDuration;

        return 1.0f - std::min(elapsed / duration, 1.0f);
    }

    void LaserStrokes::start(std::string laserId, StrokeParameters parameters, std::chrono::milliseconds holdDuration,
                             std::chrono::milliseconds fadeDuration, Clock::time_point now)
    {
        removeFadedStrokes(now);

        m_strokes.erase(std::remove_if(m_strokes.begin(), m_strokes.end(), hasId(laserId)), m_strokes.end());

        m_strokes.push_back(std::make_shared<LocalLaser>(std::move(laserId), std::move(parameters), holdDuration, fadeDuration, now));
    }

    void LaserStrokes::addPoints(std::string_view laserId, const std::vector<TwkMath::Vec2f>& points, const std::vector<float>& widths,
                                 Clock::time_point now)
    {
        LocalLaser* laser = find(laserId);
        if (laser != nullptr)
        {
            laser->addPoints(points, widths, now);
        }
    }

    void LaserStrokes::end(std::string_view laserId, Clock::time_point now)
    {
        LocalLaser* laser = find(laserId);
        if (laser != nullptr)
        {
            laser->end(now);
        }
    }

    const std::vector<std::shared_ptr<LocalLaser>>& LaserStrokes::strokes(Clock::time_point now)
    {
        removeFadedStrokes(now);
        return m_strokes;
    }

    LocalLaser* LaserStrokes::find(std::string_view laserId)
    {
        const auto laser = std::find_if(m_strokes.begin(), m_strokes.end(), hasId(laserId));

        return laser != m_strokes.end() ? laser->get() : nullptr;
    }

    void LaserStrokes::removeFadedStrokes(Clock::time_point now)
    {
        const auto isFaded = [now](const std::shared_ptr<LocalLaser>& laser) { return laser->isFaded(now); };
        m_strokes.erase(std::remove_if(m_strokes.begin(), m_strokes.end(), isFaded), m_strokes.end());
    }
} // namespace IPCore
