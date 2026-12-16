//
// Copyright (C) 2025 Autodesk, Inc. All Rights Reserved.
//
// SPDX-License-Identifier: Apache-2.0
//
#include <IPBaseNodes/PaintIPNode.h>
#include <IPCore/BrushCatalogue.h>
#include <IPCore/PaintCommand.h>
#include <IPCore/SessionIPNode.h>
#include <IPCore/Exception.h>
#include <IPCore/IPGraph.h>
#include <TwkGLF/GL.h>
#include <TwkGLText/TwkGLText.h>
#include <TwkMath/Iostream.h>
#include <algorithm>
#include <chrono>
#include <exception>
#include <optional>
#include <ostream>
#include <mutex>
#include <optional>
#include <stl_ext/string_algo.h>
#include <cstdlib>
#include <IPCore/ShaderCommon.h>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace
{
    using namespace IPCore;
    using PerFramePaintCommands = std::map<int, PaintIPNode::LocalCommands>;

    int getStartFrame(const TwkContainer::Component& component)
    {
        std::stringstream stringStream;
        stringStream << component.name();

        std::string property;
        std::vector<std::string> properties{};

        while (std::getline(stringStream, property, ':'))
        {
            properties.push_back(property);
        }

        if (properties.size() > 2)
        {
            try
            {
                return std::stoi(properties[2]);
            }
            catch (const std::exception& e)
            {
                std::cout << "ERROR: Unable to get the frame from the pen component: " << e.what() << "'\n";
            }
        }

        return 0;
    }

    // Calculates the opacity based on the distance from the annotated frame to
    // make the ghosted annotation more visible closer to the frame and less
    // visible further away
    float getGhostOpacity(const int frame, const int startFrame, const int duration)
    {
        constexpr float minOpacity = 0.075;
        float ghostOpacity = 1.0;

        if (frame > startFrame)
            ghostOpacity = static_cast<float>(duration) / static_cast<float>(frame - startFrame) + minOpacity;
        else if (frame < startFrame)
            ghostOpacity = static_cast<float>(duration) / static_cast<float>(startFrame - frame) + minOpacity;

        // Clamp to [0, 1]: GL blend factors are clamped by hardware, but
        // QPainter QColor alpha must stay in [0, 255] or it wraps to near-zero.
        return std::min(1.0f, ghostOpacity);
    }

    // This should be set if the paint command depends on the frame content
    // and as such cannot be cached independently of it -- such as holding or
    // ghosting, where the underlying frame needs to change even though the
    // annotation geometry remains the same.
    void setFrameDependent(PaintIPNode::LocalCommand* command, bool value)
    {
        if (auto* baseCommand = dynamic_cast<Paint::Command*>(command))
        {
            baseCommand->frameDependent = value;
        }
    }

    // Loop over all commands and separate them in 3 containers:
    // 1. Commands that are visible on the current frame (based only on their
    // visibility range settings)
    // 2. Commands that end *before* the current frame
    // 3. Commands that start *after* the current frame
    auto separateCommandsByFrameGroup(const PaintIPNode::LocalCommands& commands, const int frame, const size_t eye)
    {
        PaintIPNode::LocalCommands currentFrameCommands; // visible commands, excluding hold and ghost
        PerFramePaintCommands beforeCommands;
        PerFramePaintCommands afterCommands;

        for (auto* localCommand : commands)
        {
            // Skip invisible annotations
            if (localCommand->eye != 2 && localCommand->eye != eye)
            {
                continue;
            }

            // Don't add polylines with 0 points (stamp strokes use stampInstances instead)
            if (auto* localPolyLine = dynamic_cast<PaintIPNode::LocalPolyLine*>(localCommand))
            {
                if (localPolyLine != nullptr && localPolyLine->npoints <= 0 && localPolyLine->stampInstances.empty())
                {
                    continue;
                }
            }

            const int startFrame = localCommand->startFrame;
            const int endFrame = startFrame + localCommand->duration - 1;

            if (frame >= startFrame && frame <= endFrame) // Command is visible on the current frame
            {
                currentFrameCommands.push_back(localCommand);
            }
            else
            {
                if (endFrame < frame) // Command ends before the current frame
                {
                    const int absDelta = frame - endFrame;
                    beforeCommands[absDelta].push_back(localCommand);
                }
                else
                { // Command starts after the current frame
                    const int absDelta = startFrame - frame;
                    afterCommands[absDelta].push_back(localCommand);
                }
            }
        }

        return std::make_tuple(currentFrameCommands, beforeCommands, afterCommands);
    }

    void addBeforeCommands(PaintIPNode::LocalCommands* allCommands, PaintIPNode::LocalCommands* currentFrameCommands,
                           const PerFramePaintCommands& beforeCommands, const PaintEffects& paintEffects, const int frame)
    {
        int levelIndex = 1;
        bool isHoldedCommandsInFirstLevel = false;

        bool isNewAnnotation = std::any_of(currentFrameCommands->begin(), currentFrameCommands->end(),
                                           [&frame](const auto* command) { return command->startFrame == frame; });

        for (const auto& beforeCommand : beforeCommands)
        {
            int ghostLevel = levelIndex - (isHoldedCommandsInFirstLevel ? 1 : 0);

            for (auto* command : beforeCommand.second)
            {
                // Keep held annotations on the current frame only if there is no new annotation to add
                const bool isHeld = levelIndex == 1 && paintEffects.hold != 0 && !isNewAnnotation;

                if (isHeld)
                {
                    isHoldedCommandsInFirstLevel = true;
                    command->ghostOn = true;
                    setFrameDependent(command, true);

                    if (auto* polyLine = dynamic_cast<PaintIPNode::LocalPolyLine*>(command))
                    {
                        command->ghostColor = polyLine->color;
                    }
                    else if (auto* text = dynamic_cast<PaintIPNode::LocalText*>(command))
                    {
                        command->ghostColor = text->color;
                    }
                    else if (auto* rect = dynamic_cast<PaintIPNode::LocalRect*>(command))
                    {
                        command->ghostColor = rect->borderColor;
                    }
                    else if (auto* ellipse = dynamic_cast<PaintIPNode::LocalEllipse*>(command))
                    {
                        command->ghostColor = ellipse->borderColor;
                    }
                    else if (auto* arrow = dynamic_cast<PaintIPNode::LocalArrow*>(command))
                    {
                        command->ghostColor = arrow->borderColor;
                    }
                    else if (auto* line = dynamic_cast<PaintIPNode::LocalLine*>(command))
                    {
                        command->ghostColor = line->borderColor;
                    }

                    currentFrameCommands->push_back(command);
                }

                if (!isHeld && paintEffects.ghost != 0 && paintEffects.ghostBefore >= ghostLevel)
                {
                    command->ghostOn = true;
                    setFrameDependent(command, true);
                    command->ghostColor = PaintIPNode::Color(1.0, 0.0, 0.0, 1.0); // Ghosted "Before" commands
                                                                                  // are drawn in green
                    command->ghostColor[3] = getGhostOpacity(frame, command->startFrame, command->duration);
                    allCommands->push_back(command);
                }
            }
            levelIndex++;
        }
    }

    void addAfterCommands(PaintIPNode::LocalCommands* allCommands, const PerFramePaintCommands& afterCommands,
                          const PaintEffects& paintEffects, const int frame)
    {
        int levelIndex = 1;

        for (const auto& afterCommand : afterCommands)
        {
            for (auto* command : afterCommand.second)
            {
                if (paintEffects.ghost != 0 && paintEffects.ghostAfter >= levelIndex)
                {
                    command->ghostOn = true;
                    setFrameDependent(command, true);
                    command->ghostColor = PaintIPNode::Color(0.0, 1.0, 0.0,
                                                             1.0); // Ghosted "After" commands are drawn in red
                    command->ghostColor[3] = getGhostOpacity(frame, command->startFrame, command->duration);
                    allCommands->push_back(command);
                }
            }
            levelIndex++;
        }
    }

    void addVisibleCommands(PaintIPNode::LocalCommands* allCommands, const PaintIPNode::LocalCommands& currentFrameCommands)
    {
        for (auto* command : currentFrameCommands)
        {
            command->ghostOn = false;
            allCommands->push_back(command);
        }
    }

    PaintIPNode::LocalCommands generateVisibleCommands(const PaintIPNode::LocalCommands& commands, const int frame, const size_t eye,
                                                       const PaintEffects& paintEffects)
    {
        PaintIPNode::LocalCommands allCommands;          // visible commands, including hold and ghost
        PaintIPNode::LocalCommands currentFrameCommands; // visible commands, excluding hold and ghost
        PerFramePaintCommands beforeCommands;
        PerFramePaintCommands afterCommands;

        // Reset frameDependent up front since LocalCommand objects persist across frames
        for (auto* command : commands)
        {
            setFrameDependent(command, false);
        }

        std::tie(currentFrameCommands, beforeCommands, afterCommands) = separateCommandsByFrameGroup(commands, frame, eye);

        addBeforeCommands(&allCommands, &currentFrameCommands, beforeCommands, paintEffects, frame);
        addAfterCommands(&allCommands, afterCommands, paintEffects, frame);
        addVisibleCommands(&allCommands, currentFrameCommands);

        return allCommands;
    }

    // Read a property's first value, falling back to defaultVal when absent or
    // empty.  T must be constructible from PropT::value_type — e.g. Col4f from
    // Vec4f, or int from int.  Scalar identity and cross-type construction both
    // work because T(expr) is the functional-cast form of the constructor call.
    template <typename PropT, typename T> T readProp(const TwkContainer::Component* c, const char* name, T defaultVal)
    {
        const PropT* p = c->property<PropT>(name);
        return (p && p->size()) ? T(p->front()) : std::move(defaultVal);
    }

    // Look up or insert an entry in a Component*-keyed map.  On first
    // insertion the new entry is also appended to commands so the render
    // loop picks it up without a full recompile.
    template <typename MapT, typename CmdsT> typename MapT::mapped_type& insertOrGet(MapT& map, TwkContainer::Component* c, CmdsT& commands)
    {
        const size_t prevSize = map.size();
        auto& entry = map[c];
        if (prevSize != map.size())
            commands.push_back(&entry);
        return entry;
    }

    StrokeParameters readStrokeParameters(const TwkContainer::Component* component)
    {
        StrokeParameters parameters(readProp<TwkContainer::StringProperty>(component, "brush", std::string("circle")));
        Paint::BrushDefaults& brushParameters = parameters.brushParameters;

        parameters.width = readProp<TwkContainer::FloatProperty>(component, "width", parameters.width);
        parameters.color = readProp<TwkContainer::Vec4fProperty>(component, "color", parameters.color);
        parameters.join = readProp<TwkContainer::IntProperty>(component, "join", parameters.join);
        parameters.cap = readProp<TwkContainer::IntProperty>(component, "cap", parameters.cap);
        parameters.mode = readProp<TwkContainer::IntProperty>(component, "mode", parameters.mode);
        parameters.blendMode = readProp<TwkContainer::IntProperty>(component, "blendMode", parameters.blendMode);
        parameters.splat = readProp<TwkContainer::IntProperty>(component, "splat", parameters.splat);
        parameters.debug = readProp<TwkContainer::IntProperty>(component, "debug", parameters.debug);

        brushParameters.hardness = readProp<TwkContainer::FloatProperty>(component, "hardness", brushParameters.hardness);
        brushParameters.spacingBias = readProp<TwkContainer::FloatProperty>(component, "spacingBias", brushParameters.spacingBias);
        brushParameters.spacingJitter = readProp<TwkContainer::FloatProperty>(component, "spacingJitter", brushParameters.spacingJitter);
        brushParameters.opacityJitter = readProp<TwkContainer::FloatProperty>(component, "opacityJitter", brushParameters.opacityJitter);
        brushParameters.radiusJitter = readProp<TwkContainer::FloatProperty>(component, "radiusJitter", brushParameters.radiusJitter);
        brushParameters.rotationJitter = readProp<TwkContainer::FloatProperty>(component, "rotationJitter", brushParameters.rotationJitter);
        brushParameters.rotateToStroke = readProp<TwkContainer::IntProperty>(component, "rotateToStroke", brushParameters.rotateToStroke);
        brushParameters.angle = readProp<TwkContainer::FloatProperty>(component, "angle", brushParameters.angle);
        brushParameters.squish = readProp<TwkContainer::FloatProperty>(component, "squish", brushParameters.squish);
        brushParameters.flow = readProp<TwkContainer::FloatProperty>(component, "flow", brushParameters.flow);

        return parameters;
    }

    // Parses the "runs" property, a flat list of [start, length, flags] triples.
    std::vector<PaintIPNode::TextRun> readTextRuns(const TwkContainer::Component* component)
    {
        constexpr size_t kValuesPerRun = 3;
        std::vector<PaintIPNode::TextRun> runs;
        const auto* runsProp = component->property<TwkContainer::IntProperty>("runs");
        if (runsProp == nullptr)
        {
            return runs;
        }
        const std::vector<int>& values = runsProp->valueContainer();
        for (size_t index = 0; index + kValuesPerRun <= values.size(); index += kValuesPerRun)
        {
            runs.push_back({values[index], values[index + 1], values[index + 2]});
        }
        return runs;
    }

} // namespace

namespace IPCore
{
    using namespace std;
    using namespace stl_ext;
    using namespace TwkContainer;
    using namespace TwkMath;
    using namespace TwkPaint;
    using namespace TwkGLText;

    PaintIPNode::PaintIPNode(const std::string& name, const NodeDefinition* def, IPGraph* g, GroupIPNode* group)
        : IPNode(name, def, g, group)
    {
        //
        //  This is version 2 because we changed the coordinate system to
        //  one that's consistant regardless of the image orientation.
        //

        setMaxInputs(1);

        declareProperty<IntProperty>("paint.nextId", 0);
        declareProperty<IntProperty>("paint.nextAnnotationId", 0);
        declareProperty<IntProperty>("paint.show", 1);
        declareProperty<StringProperty>("paint.exclude");
        declareProperty<StringProperty>("paint.include");

        m_tag = createComponent("tag");
    }

    PaintIPNode::~PaintIPNode() {}

    StrokeParameters::StrokeParameters(std::string brushName)
        : brush(std::move(brushName))
        , brushEntry(Paint::bundledCatalogue().brushEntry(brush))
        , brushParameters(brushEntry != nullptr ? brushEntry->params : Paint::BrushDefaults{})
    {
    }

    void PaintIPNode::LocalPolyLine::update(const StrokeParameters& parameters, const std::vector<TwkMath::Vec2f>& inputPoints,
                                            const std::vector<float>& inputWidths)
    {
        width = parameters.width;
        color = parameters.color;
        brush = parameters.brush;
        debug = parameters.debug;
        join = parameters.join;
        cap = parameters.cap;
        mode = parameters.blendMode == Paint::PolyLine::StampBlendMode::Eraser ? Paint::PolyLine::EraseMode : parameters.mode;
        splat = parameters.splat;
        smoothingWidth = splat ? 0.25 : 1.0;
        hardness = parameters.brushParameters.hardness;
        stampBlendMode = parameters.blendMode;

        if (parameters.brushEntry != nullptr)
        {
            tipTexture = parameters.brushEntry->tip;
        }
        else
        {
            tipTexture.clear();
        }

        if (inputPoints.empty())
        {
            points.clear();
            widths.clear();
            stampInstances.clear();
            npoints = 0;
        }
        else if (parameters.brushEntry != nullptr)
        {
            updateStamps(parameters.brushParameters, inputPoints, inputWidths);
        }
        else
        {
            updateRibbon(inputPoints, inputWidths);
        }

        built = false;
    }

    void PaintIPNode::LocalPolyLine::updateStamps(const Paint::BrushDefaults& brushParameters,
                                                  const std::vector<TwkMath::Vec2f>& inputPoints, const std::vector<float>& inputWidths)
    {
        const size_t completePointCount = std::min(inputPoints.size(), inputWidths.size());

        if (m_stampPlacer == nullptr && completePointCount > 0)
        {
            TwkPaint::BrushParams placerParameters;
            placerParameters.radius = width;
            placerParameters.opacity = brushParameters.flow;
            placerParameters.spacingBias = brushParameters.spacingBias;
            placerParameters.spacingJitter = brushParameters.spacingJitter;
            placerParameters.opacityJitter = brushParameters.opacityJitter;
            placerParameters.radiusJitter = brushParameters.radiusJitter;
            placerParameters.rotationJitter = brushParameters.rotationJitter;
            placerParameters.rotateToStroke = brushParameters.rotateToStroke;
            placerParameters.angle = brushParameters.angle;
            placerParameters.squish = brushParameters.squish;
            m_stampPlacer = std::make_unique<TwkPaint::StampPath>(placerParameters);
        }

        if (m_addedPointCount == 1 && completePointCount > 1)
        {
            stampInstances.clear();
        }

        for (size_t i = m_addedPointCount; i < completePointCount; i++)
        {
            m_stampPlacer->add_point(inputPoints[i], inputWidths[i]);
            TwkPaint::StampInstance stamp;
            while (m_stampPlacer->next(stamp))
            {
                stampInstances.push_back(stamp);
            }

            if (completePointCount == 1)
            {
                stampInstances.push_back(
                    {inputPoints[i], inputWidths[i], brushParameters.flow, brushParameters.angle, brushParameters.squish});
            }
        }

        m_addedPointCount = completePointCount;

        // npoints mirrors stampInstances so hash() changes as stamps accumulate which invalidates the render cache mid-stroke.
        npoints = stampInstances.size();
    }

    void PaintIPNode::LocalPolyLine::updateRibbon(const std::vector<TwkMath::Vec2f>& inputPoints, const std::vector<float>& inputWidths)
    {
        points.assign(inputPoints.begin(), inputPoints.end());
        npoints = inputPoints.size();

        if (inputWidths.size() == inputPoints.size())
        {
            widths.assign(inputWidths.begin(), inputWidths.end());
        }
        else
        {
            widths.clear();
        }
    }

    void PaintIPNode::compilePenComponent(Component* c)
    {
        LocalPolyLine& polyLine = insertOrGet(m_penStrokes, c, m_commands);

        polyLine.version = readProp<TwkContainer::IntProperty>(c, "version", protocolVersion());
        polyLine.eye = readProp<TwkContainer::IntProperty>(c, "eye", 2);
        polyLine.duration = readProp<TwkContainer::IntProperty>(c, "duration", 1);

        const TwkContainer::IntProperty* startFrameProperty = c->property<TwkContainer::IntProperty>("startFrame");
        polyLine.startFrame =
            (startFrameProperty != nullptr && startFrameProperty->size() != 0) ? startFrameProperty->front() : getStartFrame(*c);

        const TwkContainer::Vec2fProperty* pointsProperty = c->property<TwkContainer::Vec2fProperty>("points");
        const TwkContainer::FloatProperty* widthProperty = c->property<TwkContainer::FloatProperty>("width");
        const std::vector<TwkMath::Vec2f> noPoints;
        const std::vector<float> noWidths;

        const StrokeParameters strokeParameters = readStrokeParameters(c);
        const std::vector<TwkMath::Vec2f>& inputPoints = pointsProperty != nullptr ? pointsProperty->valueContainer() : noPoints;
        const std::vector<float>& inputWidths = widthProperty != nullptr ? widthProperty->valueContainer() : noWidths;

        polyLine.update(strokeParameters, inputPoints, inputWidths);
    }

    TwkMath::Col4f PaintIPNode::LocalCommand::effectiveColor(const TwkMath::Col4f& color) const
    {
        if (!ghostOn)
        {
            return color;
        }

        return {ghostColor.x, ghostColor.y, ghostColor.z, color.w * ghostColor.w};
    }

    void PaintIPNode::LocalCommand::hashGhostState(std::ostream& ostream) const
    {
        ostream << "g" << ghostOn;
        if (ghostOn)
        {
            ostream << ghostColor;
        }
    }

    PaintIPNode::LocalLaser::LocalLaser(std::chrono::milliseconds holdDuration, std::chrono::milliseconds fadeDuration,
                                        Clock::time_point startTime)
        : m_holdDuration(holdDuration)
        , m_fadeDuration(fadeDuration)
        , m_endTime(startTime + inactivityTimeout)
    {
    }

    void PaintIPNode::LocalLaser::restartInactivityTimeout(Clock::time_point now)
    {
        if (isEnded(now))
        {
            return;
        }

        m_endTime = now + inactivityTimeout;
    }

    void PaintIPNode::LocalLaser::end(Clock::time_point now)
    {
        if (isEnded(now))
        {
            return;
        }

        m_endTime = now;
    }

    bool PaintIPNode::LocalLaser::isEnded(Clock::time_point now) const { return now >= m_endTime; }

    bool PaintIPNode::LocalLaser::isFaded(Clock::time_point now) const { return fade(now) <= 0.0f; }

    float PaintIPNode::LocalLaser::fade(Clock::time_point now) const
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

    TwkMath::Col4f PaintIPNode::LocalLaser::effectiveColor(const TwkMath::Col4f& color) const
    {
        return {color.x, color.y, color.z, color.w * fade(Clock::now())};
    }

    void PaintIPNode::LocalLaser::hash(std::ostream& ostream) const
    {
        LocalPolyLine::hash(ostream);
        ostream << "f" << fade(Clock::now());
    }

    void PaintIPNode::LocalText::hash(std::ostream& ostream) const
    {
        LocalPaintCommand<Paint::Text>::hash(ostream);
        const auto [selectionStart, selectionEnd] = selection.value_or(std::pair{-1, -1});
        ostream << fontFamily << fontSize << fontWeight << fontStyle << textDecoration << caret.value_or(-1) << selectionStart
                << selectionEnd;
        for (const TextRun& run : runs)
        {
            ostream << ';' << run.start << ',' << run.length << ',' << run.flags;
        }
        ostream << ';' << wrapWidth;
    }

    void PaintIPNode::compileTextComponent(Component* c)
    {
        LocalText& p = insertOrGet(m_texts, c, m_commands);

        // ptsize and scale are retained for session-file compatibility but are no
        // longer used for rendering (FTGL removed; all text renders via QPainter).
        p.ptsize = readProp<FloatProperty>(c, "size", 0.01f) * 100.0f * 100.0f;
        p.scale = readProp<FloatProperty>(c, "scale", 1.0f) / 80.0f / 10.0f;
        p.rotation = readProp<FloatProperty>(c, "rotation", 0.0f);
        p.spacing = readProp<FloatProperty>(c, "spacing", 1.0f);
        p.pos = readProp<Vec2fProperty>(c, "position", Vec2f(0.0f, 0.0f));
        p.color = readProp<Vec4fProperty>(c, "color", Vec4f(1.0f, 1.0f, 1.0f, 1.0f));
        p.font = readProp<StringProperty>(c, "font", string(""));
        p.text = readProp<StringProperty>(c, "text", string(""));
        p.origin = readProp<StringProperty>(c, "origin", string(""));
        p.eye = readProp<IntProperty>(c, "eye", 2);
        p.startFrame = readProp<IntProperty>(c, "startFrame", 0);
        p.duration = readProp<IntProperty>(c, "duration", 0);

        p.fontFamily = readProp<StringProperty>(c, "fontFamily", string(""));
        // Legacy (pre-QFont) sessions have no fontSize property. fontSize is a WCS
        // fraction of image height (see PaintCommand::Text::execute), whereas the
        // old FTGL renderer drew glyphs sized by ptsize (computed above) directly
        // in font-design units, then placed them via modelviewMatrix*S*T where
        // S = makeScale(p.scale). Composing S*T shows a font-space vertex of
        // magnitude g lands at a WCS-space offset of g * p.scale -- the same WCS
        // space fontSize/border_width live in -- so ptsize * p.scale is exactly
        // the legacy visual height already expressed as a WCS fraction. (p.scale
        // itself already folds in the raw "scale" property's /800 legacy divisor,
        // set just above.)
        const FloatProperty* fontSizeProp = c->property<FloatProperty>("fontSize");
        p.fontSize = (fontSizeProp && fontSizeProp->size()) ? fontSizeProp->front() : p.ptsize * p.scale;
        p.fontWeight = readProp<StringProperty>(c, "fontWeight", string("normal"));
        p.fontStyle = readProp<StringProperty>(c, "fontStyle", string("normal"));
        p.textDecoration = readProp<StringProperty>(c, "textDecoration", string("none"));
        p.caret = readProp<IntProperty>(c, "caret", std::optional<int>{});
        const IntProperty* selectionProp = c->property<IntProperty>("selection");
        p.selection = (selectionProp != nullptr && selectionProp->size() == 2)
                          ? std::optional{std::pair{(*selectionProp)[0], (*selectionProp)[1]}}
                          : std::nullopt;
        p.runs = readTextRuns(c);
        p.wrapWidth = readProp<FloatProperty>(c, "wrapWidth", 0.0f);
    }

    void PaintIPNode::compileRectComponent(Component* c)
    {
        LocalRect& r = insertOrGet(m_rects, c, m_commands);
        r.min = readProp<Vec2fProperty>(c, "min", Vec2f(0.0f, 0.0f));
        r.max = readProp<Vec2fProperty>(c, "max", Vec2f(0.1f, 0.1f));
        r.innerColor = readProp<Vec4fProperty>(c, "innerColor", Col4f(1.0f, 1.0f, 1.0f, 0.0f));
        r.borderColor = readProp<Vec4fProperty>(c, "borderColor", Col4f(1.0f, 1.0f, 1.0f, 1.0f));
        r.borderWidth = readProp<FloatProperty>(c, "borderWidth", 0.002f);
        r.eye = readProp<IntProperty>(c, "eye", 2);
        r.startFrame = readProp<IntProperty>(c, "startFrame", getStartFrame(*c));
        r.duration = readProp<IntProperty>(c, "duration", 1);
    }

    void PaintIPNode::compileEllipseComponent(Component* c)
    {
        LocalEllipse& e = insertOrGet(m_ellipses, c, m_commands);
        e.min = readProp<Vec2fProperty>(c, "min", Vec2f(0.0f, 0.0f));
        e.max = readProp<Vec2fProperty>(c, "max", Vec2f(0.1f, 0.1f));
        e.innerColor = readProp<Vec4fProperty>(c, "innerColor", Col4f(1.0f, 1.0f, 1.0f, 0.0f));
        e.borderColor = readProp<Vec4fProperty>(c, "borderColor", Col4f(1.0f, 1.0f, 1.0f, 1.0f));
        e.borderWidth = readProp<FloatProperty>(c, "borderWidth", 0.002f);
        e.eye = readProp<IntProperty>(c, "eye", 2);
        e.startFrame = readProp<IntProperty>(c, "startFrame", getStartFrame(*c));
        e.duration = readProp<IntProperty>(c, "duration", 1);
    }

    void PaintIPNode::compileArrowComponent(Component* c)
    {
        LocalArrow& a = insertOrGet(m_arrows, c, m_commands);
        a.startPos = readProp<Vec2fProperty>(c, "startPos", Vec2f(0.0f, 0.0f));
        a.endPos = readProp<Vec2fProperty>(c, "endPos", Vec2f(0.1f, 0.0f));
        a.innerColor = readProp<Vec4fProperty>(c, "innerColor", Col4f(1.0f, 1.0f, 1.0f, 1.0f));
        a.borderColor = readProp<Vec4fProperty>(c, "borderColor", Col4f(1.0f, 1.0f, 1.0f, 1.0f));
        a.thickness = readProp<FloatProperty>(c, "thickness", 0.005f);
        a.borderWidth = readProp<FloatProperty>(c, "borderWidth", 0.001f);
        a.eye = readProp<IntProperty>(c, "eye", 2);
        a.startFrame = readProp<IntProperty>(c, "startFrame", getStartFrame(*c));
        a.duration = readProp<IntProperty>(c, "duration", 1);
    }

    void PaintIPNode::compileLineComponent(Component* c)
    {
        LocalLine& l = insertOrGet(m_lines, c, m_commands);
        l.startPos = readProp<Vec2fProperty>(c, "startPos", Vec2f(0.0f, 0.0f));
        l.endPos = readProp<Vec2fProperty>(c, "endPos", Vec2f(0.1f, 0.0f));
        l.borderColor = readProp<Vec4fProperty>(c, "borderColor", Col4f(1.0f, 1.0f, 1.0f, 1.0f));
        l.borderWidth = readProp<FloatProperty>(c, "borderWidth", 0.002f);
        l.eye = readProp<IntProperty>(c, "eye", 2);
        l.startFrame = readProp<IntProperty>(c, "startFrame", getStartFrame(*c));
        l.duration = readProp<IntProperty>(c, "duration", 1);
    }

    void PaintIPNode::compileFrame(Component* comp)
    {
        const StringProperty* orderP = comp->property<StringProperty>("order");
        size_t s = orderP->size();

        const string frameName = comp->name().substr(6);
        int frame = atoi(frameName.c_str());

        Components& fcomps = m_frameMap[frame];
        fcomps.clear();

        for (size_t i = 0; i < s; i++)
        {
            const string& c = (*orderP)[i];
            if (Component* fc = component(c))
            {
                fcomps.push_back(fc);
            }
        }
    }

    void PaintIPNode::setPaintEffects()
    {
        IPNode* sessionNode = graph()->sessionNode();
        if (sessionNode != nullptr)
        {
            const IntProperty* holdProperty = sessionNode->property<IntProperty>("paintEffects", "hold");
            const IntProperty* ghostProperty = sessionNode->property<IntProperty>("paintEffects", "ghost");
            const IntProperty* ghostBeforeProperty = sessionNode->property<IntProperty>("paintEffects", "ghostBefore");
            const IntProperty* ghostAfterProperty = sessionNode->property<IntProperty>("paintEffects", "ghostAfter");

            if (holdProperty != nullptr && holdProperty->size() != 0)
            {
                m_paintEffects.hold = holdProperty->front();
            }

            if (ghostProperty != nullptr && ghostProperty->size() != 0)
            {
                m_paintEffects.ghost = ghostProperty->front();
            }

            if (ghostBeforeProperty != nullptr && ghostBeforeProperty->size() != 0)
            {
                m_paintEffects.ghostBefore = ghostBeforeProperty->front();
            }

            if (ghostAfterProperty != nullptr && ghostAfterProperty->size() != 0)
            {
                m_paintEffects.ghostAfter = ghostAfterProperty->front();
            }
        }
    }

    void PaintIPNode::propertyChanged(const Property* p)
    {
        if (const Component* c = componentOf(p))
        {
            std::lock_guard<std::mutex> commandsGuard{m_commandsMutex};

            const string& cname = c->name();

            // "pen:" is 4 chars — component name must have at least 5 chars total
            if (cname.size() > 4 && cname.substr(0, 4) == "pen:")
                compilePenComponent((Component*)c);

            // "text:" and "rect:" and "line:" are 5 chars
            if (cname.size() > 5)
            {
                const string s5 = cname.substr(0, 5);
                if (s5 == "text:")
                    compileTextComponent((Component*)c);
                else if (s5 == "rect:")
                    compileRectComponent((Component*)c);
                else if (s5 == "line:")
                    compileLineComponent((Component*)c);
            }

            // "frame:" and "arrow:" are 6 chars
            if (cname.size() > 6)
            {
                const string s6 = cname.substr(0, 6);
                if (s6 == "frame:")
                    compileFrame((Component*)c);
                else if (s6 == "arrow:")
                    compileArrowComponent((Component*)c);
            }

            // "ellipse:" is 8 chars
            if (cname.size() > 8 && cname.substr(0, 8) == "ellipse:")
                compileEllipseComponent((Component*)c);
        }

        IPNode::propertyChanged(p);
    }

    static void fixV1Coordinates(Vec2fProperty* p, const IPNode::ImageStructureInfo& info)
    {
        const float aspect = float(info.width) / float(info.height) / 2.0;
        const Mat44f& O = info.orientation;
        Mat33f M(O(0, 0), O(0, 1), O(0, 2), O(1, 0), O(1, 1), O(1, 2), O(2, 0), O(2, 1), O(2, 2));

        //
        //  DPX orientation was modified so it has to be treated uniquely
        //

        // const bool skip = info.proxy.hasAttribute("DPX/Version") &&
        // info.dataType != FrameBuffer::PACKED_R10_G10_B10_X2;

        // if (skip) return;

        for (Vec2f *v = p->data(), *e = p->data() + p->size(); v != e; v++)
        {
            (*v) = ((*v) - Vec2f(aspect, .5)) * M;
        }
    }

    void PaintIPNode::readCompleted(const string& typeName, unsigned int version)
    {
        Components& comps = components();

        if (version == 1)
        {
            //
            //  Need to transform the cooridinates to version 2 style
            //

            ImageStructureInfo info = imageStructureInfo(graph()->contextForFrame(graph()->cache().inFrame()));

            for (size_t i = 0; i < comps.size(); i++)
            {
                Component* c = comps[i];

                if (c->name().size() > 4)
                {
                    string s = c->name().substr(0, 4);

                    if (s == "pen:")
                    {
                        if (Vec2fProperty* p = c->property<Vec2fProperty>("points"))
                        {
                            fixV1Coordinates(p, info);
                        }

                        //
                        //  Transfer old version number information to
                        //  paint stroke so its rendered correct by RV > 4
                        //

                        ostringstream name;
                        name << c->name() << ".version";
                        declareProperty<IntProperty>(name.str(), version);
                    }
                }

                if (c->name().size() > 5)
                {
                    string s = c->name().substr(0, 5);

                    if (s == "text:")
                    {
                        if (Vec2fProperty* p = c->property<Vec2fProperty>("position"))
                        {
                            fixV1Coordinates(p, info);
                        }
                    }
                }
            }
        }
        else if (version == 2)
        {
            //
            //  In paint version 2 (and 1) files, the "replace" pen
            //  strokes were rendered using blending which cannot be
            //  replicated using shaders. So these are marked as such. New
            //  paint strokes will have the new shader based rendering
            //  which does not rely on blending.
            //

            for (size_t i = 0; i < comps.size(); i++)
            {
                Component* c = comps[i];

                if (c->name().size() > 4)
                {
                    string s = c->name().substr(0, 4);

                    if (s == "pen:")
                    {
                        ostringstream name;
                        name << c->name() << ".version";
                        declareProperty<IntProperty>(name.str(), version);
                    }
                }
            }
        }

        for (size_t i = 0; i < comps.size(); i++)
        {
            Component* c = comps[i];
            const string& cname = c->name();

            // "pen:" is 4 chars
            if (cname.size() > 4 && cname.substr(0, 4) == "pen:")
                compilePenComponent(c);

            // "text:", "rect:", "line:" are 5 chars
            if (cname.size() > 5)
            {
                const string s5 = cname.substr(0, 5);
                if (s5 == "text:")
                    compileTextComponent(c);
                else if (s5 == "rect:")
                    compileRectComponent(c);
                else if (s5 == "line:")
                    compileLineComponent(c);
            }

            // "frame:", "arrow:" are 6 chars
            if (cname.size() > 6)
            {
                const string s6 = cname.substr(0, 6);
                if (s6 == "frame:")
                    compileFrame(c);
                else if (s6 == "arrow:")
                    compileArrowComponent(c);
            }

            // "ellipse:" is 8 chars
            if (cname.size() > 8 && cname.substr(0, 8) == "ellipse:")
                compileEllipseComponent(c);
        }

        IPNode::readCompleted(typeName, version);
    }

    IPImage* PaintIPNode::evaluate(const Context& context)
    {
        IPImage* head = 0;

        if (inputs().empty() || !(head = IPNode::evaluate(context)))
        {
            return IPImage::newNoImage(this);
        }

        int frame = context.frame;

        IntProperty* showP = property<IntProperty>("paint", "show");
        StringProperty* incP = property<StringProperty>("paint", "include");
        StringProperty* excP = property<StringProperty>("paint", "exclude");

        bool showPaint = !showP || showP->empty() || showP->front() == 1;

        if (context.thread == IPNode::CacheEvalThread)
        {
            showPaint = false; // We don't want to compute annotations when only
                               // evaluating for caching
        }

        if (showPaint)
        {
            std::lock_guard<std::mutex> commandsGuard{m_commandsMutex};

            // generateVisibleCommands should only get the commands that are in
            // the order stack (e.g. m_frameMap)
            LocalCommands frameCommands{};
            for (const auto& frame : m_frameMap)
            {
                const Components& frameComponents = frame.second;
                for (const auto& frameComponent : frameComponents)
                {
                    if (m_penStrokes.count(frameComponent) > 0)
                    {
                        frameCommands.push_back(&m_penStrokes[frameComponent]);
                    }
                    else if (m_texts.count(frameComponent) > 0)
                    {
                        frameCommands.push_back(&m_texts[frameComponent]);
                    }
                    else if (m_rects.count(frameComponent) > 0)
                    {
                        frameCommands.push_back(&m_rects[frameComponent]);
                    }
                    else if (m_ellipses.count(frameComponent) > 0)
                    {
                        frameCommands.push_back(&m_ellipses[frameComponent]);
                    }
                    else if (m_arrows.count(frameComponent) > 0)
                    {
                        frameCommands.push_back(&m_arrows[frameComponent]);
                    }
                    else if (m_lines.count(frameComponent) > 0)
                    {
                        frameCommands.push_back(&m_lines[frameComponent]);
                    }
                }
            }

            setPaintEffects();

            LocalCommands visibleCommands = generateVisibleCommands(frameCommands, frame, context.eye, m_paintEffects);

            for (auto* visibleCommand : visibleCommands)
            {
                if (auto* polyLine = dynamic_cast<PaintIPNode::LocalPolyLine*>(visibleCommand))
                {
                    head->commands.push_back(polyLine);
                }
                else if (auto* localText = dynamic_cast<PaintIPNode::LocalText*>(visibleCommand))
                {
                    head->commands.push_back(localText);
                }
                else if (auto* localRect = dynamic_cast<PaintIPNode::LocalRect*>(visibleCommand))
                {
                    head->commands.push_back(localRect);
                }
                else if (auto* localEllipse = dynamic_cast<PaintIPNode::LocalEllipse*>(visibleCommand))
                {
                    head->commands.push_back(localEllipse);
                }
                else if (auto* localArrow = dynamic_cast<PaintIPNode::LocalArrow*>(visibleCommand))
                {
                    head->commands.push_back(localArrow);
                }
                else if (auto* localLine = dynamic_cast<PaintIPNode::LocalLine*>(visibleCommand))
                {
                    head->commands.push_back(localLine);
                }
            }
        }
        if (m_tag = component("tag"))
        {
            const Component::Container& props = m_tag->properties();

            for (size_t i = 0; i < props.size(); i++)
            {
                if (const StringProperty* sp = dynamic_cast<StringProperty*>(props[i]))
                {
                    if (sp->size())
                    {
                        head->tagMap[sp->name()] = sp->front();
                    }
                }
            }
        }

        return head;
    }

} // namespace IPCore
