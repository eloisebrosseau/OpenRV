//
// Copyright (C) 2025 Autodesk, Inc. All Rights Reserved.
//
// SPDX-License-Identifier: Apache-2.0
//
#ifndef __IPGraph__PaintIPNode__h__
#define __IPGraph__PaintIPNode__h__
#include <IPCore/BrushCatalogue.h>
#include <IPCore/IPNode.h>
#include <IPCore/PaintCommand.h>
#include <TwkMath/Color.h>
#include <TwkPaint/StampPath.h>
#include <chrono>
#include <map>
#include <memory>
#include <optional>
#include <ostream>
#include <string>
#include <utility>
#include <vector>

namespace IPCore
{

    //
    //  PaintIPNode
    //
    //  Looks for components like type:NNNN where type is one of:
    //
    //      text
    //          Vec4 color
    //          float size
    //          Vec2 point
    //          float angle
    //          string text
    //

    struct PaintEffects
    {
        int hold = 0;
        int ghost = 0;
        int ghostBefore = 5;
        int ghostAfter = 5;
    };

    struct StrokeParameters
    {
        explicit StrokeParameters(std::string brushName);

        std::string brush;
        const Paint::BrushEntry* brushEntry;
        Paint::BrushDefaults brushParameters;

        float width{0.01f};
        TwkMath::Vec4f color{1.0f, 1.0f, 1.0f, 1.0f};
        TwkPaint::Path::JoinStyle join{TwkPaint::Path::RoundJoin};
        TwkPaint::Path::CapStyle cap{TwkPaint::Path::SquareCap};
        Paint::PolyLine::Mode mode{Paint::PolyLine::OverMode};
        Paint::PolyLine::StampBlendMode blendMode{Paint::PolyLine::StampBlendMode::Normal};
        bool splat{false};
        int debug{0};
    };

    class PaintIPNode : public IPNode
    {
    public:
        //
        //  Types
        //

        //
        //  Paint:: commands + per-command state local to this node.
        //

        class LocalCommand
        {
        public:
            LocalCommand() = default;
            virtual ~LocalCommand() = default;

            [[nodiscard]] virtual TwkMath::Col4f effectiveColor(const TwkMath::Col4f& color) const;

            int startFrame{};
            int duration{};
            int eye{-1};

            bool ghostOn{};
            TwkMath::Col4f ghostColor{Color(0.0)};

        protected:
            void hashGhostState(std::ostream& ostream) const;
        };

        template <typename Base>
        class LocalPaintCommand
            : public Base
            , public LocalCommand
        {
        public:
            LocalPaintCommand() = default;

            void hash(std::ostream& ostream) const override
            {
                Base::hash(ostream);
                hashGhostState(ostream);
            }
        };

        class LocalPolyLine : public LocalPaintCommand<Paint::PolyLine>
        {
        public:
            LocalPolyLine() = default;

            void update(const StrokeParameters& parameters, const std::vector<TwkMath::Vec2f>& inputPoints,
                        const std::vector<float>& inputWidths);

            std::vector<TwkPaint::StampInstance> stampInstances;

        private:
            void updateStamps(const Paint::BrushDefaults& brushParameters, const std::vector<TwkMath::Vec2f>& inputPoints,
                              const std::vector<float>& inputWidths);
            void updateRibbon(const std::vector<TwkMath::Vec2f>& inputPoints, const std::vector<float>& inputWidths);

            size_t m_addedPointCount{0};
            std::unique_ptr<TwkPaint::StampPath> m_stampPlacer;
        };

        class LocalLaser : public LocalPolyLine
        {
        public:
            using Clock = std::chrono::steady_clock;

            LocalLaser(std::chrono::milliseconds holdDuration, std::chrono::milliseconds fadeDuration, Clock::time_point startTime);

            void restartInactivityTimeout(Clock::time_point now);
            void end(Clock::time_point now);

            [[nodiscard]] bool isEnded(Clock::time_point now) const;
            [[nodiscard]] bool isFaded(Clock::time_point now) const;

            [[nodiscard]] TwkMath::Col4f effectiveColor(const TwkMath::Col4f& color) const override;
            void hash(std::ostream& ostream) const override;

        private:
            static constexpr std::chrono::milliseconds inactivityTimeout{5000};

            [[nodiscard]] float fade(Clock::time_point now) const;

            std::chrono::milliseconds m_holdDuration;
            std::chrono::milliseconds m_fadeDuration;
            Clock::time_point m_endTime;
        };

        // Protocol string constants for Text.1 font fields.
        // These are the canonical wire values shared with the Python schema —
        // use these instead of bare string literals on both sides of the comparison.
        struct FontWeight
        {
            static constexpr const char* Normal = "normal";
            static constexpr const char* Bold = "bold";
        };

        struct FontStyle
        {
            static constexpr const char* Normal = "normal";
            static constexpr const char* Italic = "italic";
        };

        struct TextDecoration
        {
            static constexpr const char* None = "none";
            static constexpr const char* Underline = "underline";
        };

        // Style bits of a text run, shared with annotate_beta's TextStyle
        struct TextRunFlags
        {
            static constexpr int kBold{1 << 0};
            static constexpr int kItalic{1 << 1};
            static constexpr int kUnderline{1 << 2};
        };

        // Range of a text component styled differently from its base font
        struct TextRun
        {
            int start{0}; // UTF-16 offset
            int length{0};
            int flags{0}; // TextRunFlags bits
        };

        class LocalText : public LocalPaintCommand<Paint::Text>
        {
        public:
            LocalText() = default;

            // QPainter renderer — fontSize is in pixels
            std::string fontFamily;
            float fontSize{24.0f};
            std::string fontWeight{FontWeight::Normal};
            std::string fontStyle{FontStyle::Normal};
            std::string textDecoration{TextDecoration::None};
            // Editing caret as a QTextCursor position (UTF-16 code units), not an index into the UTF-8 text.
            // Only set while the text box is being edited.
            std::optional<int> caret;
            // Selected range [start, end) as QTextCursor positions (UTF-16 code units). Only set while text is selected.
            std::optional<std::pair<int, int>> selection;
            std::vector<TextRun> runs;
            // Line width in the same WCS units as fontSize, 0 for no wrapping
            float wrapWidth{0.0f};

            void hash(std::ostream& ostream) const override;
        };

        /// Axis-aligned rectangle
        using LocalRect = LocalPaintCommand<Paint::ShapeRect>;

        /// Axis-aligned ellipse
        using LocalEllipse = LocalPaintCommand<Paint::ShapeEllipse>;

        /// Arrow with shaft and arrowhead at endPos
        using LocalArrow = LocalPaintCommand<Paint::ShapeArrow>;

        /// Straight line with no arrowhead
        using LocalLine = LocalPaintCommand<Paint::ShapeLine>;

        using Vec4 = TwkMath::Vec4f;
        using Vec3 = TwkMath::Vec3f;
        using Vec2 = TwkMath::Vec2f;
        using Box2 = TwkMath::Box2f;
        using Matrix = TwkMath::Mat44f;
        using Color = TwkMath::Col4f;
        using PointVector = std::vector<Vec2>;
        using FrameVector = std::vector<std::string>;
        using LocalCommands = std::vector<LocalCommand*>;
        using PenMap = std::map<Component*, LocalPolyLine>;
        using TextMap = std::map<Component*, LocalText>;
        using RectMap = std::map<Component*, LocalRect>;
        using EllipseMap = std::map<Component*, LocalEllipse>;
        using ArrowMap = std::map<Component*, LocalArrow>;
        using LineMap = std::map<Component*, LocalLine>;
        using FrameMap = std::map<int, Components>;

        PaintIPNode(const std::string& name, const NodeDefinition* def, IPGraph* graph, GroupIPNode* group);
        virtual ~PaintIPNode();

        IPImage* evaluate(const Context& context) override;

        void propertyChanged(const Property* proprety) override;
        void readCompleted(const std::string& typeName, unsigned int version) override;

    protected:
        void compilePenComponent(Component*);
        void compileTextComponent(Component*);
        void compileRectComponent(Component*);
        void compileEllipseComponent(Component*);
        void compileArrowComponent(Component*);
        void compileLineComponent(Component*);
        void compileFrame(Component*);
        void setPaintEffects();

    private:
        PenMap m_penStrokes;
        TextMap m_texts;
        RectMap m_rects;
        EllipseMap m_ellipses;
        ArrowMap m_arrows;
        LineMap m_lines;
        LocalCommands m_commands;
        Paint::PushFrameBuffer m_pushFBO;
        Paint::PopFrameBuffer m_popFBO;
        FrameMap m_frameMap;
        Component* m_tag;
        std::mutex m_commandsMutex;
        PaintEffects m_paintEffects;
        // TODO: add per-node GL texture cache for QPainter text to avoid per-frame rasterization
    };

} // namespace IPCore

#endif // __IPGraph__PaintIPNode__h__
