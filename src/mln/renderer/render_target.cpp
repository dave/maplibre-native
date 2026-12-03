#include <mln/renderer/render_target.hpp>

#include <mln/gfx/context.hpp>
#include <mln/gfx/offscreen_texture.hpp>
#include <mln/gfx/render_pass.hpp>
#include <mln/renderer/layer_group.hpp>
#include <mln/renderer/layer_tweaker.hpp>
#include <mln/renderer/paint_parameters.hpp>
#include <mln/renderer/render_tree.hpp>
#include <mln/util/logging.hpp>

#if MLN_RENDER_BACKEND_METAL
#include <mln/mtl/render_pass.hpp>
#include <mln/mtl/renderable_resource.hpp>
#endif

#include <stdexcept>

namespace mln {

RenderTarget::RenderTarget(gfx::Context& context_, const Size size, const gfx::TextureChannelDataType type)
    : context(context_) {
    offscreenTexture = context.createOffscreenTexture(size, type);
}

RenderTarget::RenderTarget(gfx::Context& context_, std::unique_ptr<gfx::OffscreenTexture> texture)
    : context(context_),
      stencil(true),
      offscreenTexture(std::move(texture)) {}

RenderTarget::~RenderTarget() = default;

const gfx::Texture2DPtr& RenderTarget::getTexture() {
    return offscreenTexture->getTexture();
};

bool RenderTarget::addLayerGroup(LayerGroupBasePtr layerGroup, const bool replace) {
    const auto index = layerGroup->getLayerIndex();
    const auto result = layerGroupsByLayerIndex.insert(std::make_pair(index, LayerGroupBasePtr{}));
    if (result.second) {
        // added
        result.first->second = std::move(layerGroup);
        return true;
    } else {
        // not added
        if (replace) {
            result.first->second = std::move(layerGroup);
            return true;
        } else {
            return false;
        }
    }
}

bool RenderTarget::removeLayerGroup(const int32_t layerIndex) {
    const auto hit = layerGroupsByLayerIndex.find(layerIndex);
    if (hit != layerGroupsByLayerIndex.end()) {
        layerGroupsByLayerIndex.erase(hit);
        return true;
    } else {
        return false;
    }
}

size_t RenderTarget::numLayerGroups() const noexcept {
    return layerGroupsByLayerIndex.size();
}

static const LayerGroupBasePtr no_group;

const LayerGroupBasePtr& RenderTarget::getLayerGroup(const int32_t layerIndex) const {
    const auto hit = layerGroupsByLayerIndex.find(layerIndex);
    return (hit == layerGroupsByLayerIndex.end()) ? no_group : hit->second;
}

void RenderTarget::upload(gfx::UploadPass& uploadPass) {
    visitLayerGroups(([&](LayerGroupBase& layerGroup) { layerGroup.upload(uploadPass); }));
}

void RenderTarget::requireTileClipping(RenderTiles tiles, const LayerGroupBasePtr& composite) {
    assert(stencil);
    requiredStencilTiles = std::move(tiles);
    dependentComposite = composite;
}

void RenderTarget::render(RenderOrchestrator& orchestrator, const RenderTree& renderTree, PaintParameters& parameters) {
    std::optional<PaintParameters::ScopedTileClipping> tileClipping;
    if (stencil) {
        tileClipping.emplace(parameters);
    }
    const auto createPass = [&] {
        parameters.renderPass = parameters.encoder->createRenderPass(
            "render target",
            {.renderable = *offscreenTexture,
             .clearColor = clearColor,
             .clearDepth = 1.0f,
             .clearStencil = stencil ? std::optional<int32_t>{0} : std::nullopt});
#if MLN_RENDER_BACKEND_OPENGL
        parameters.updateStencilBufferAvailability();
#endif
    };

    if (stencil) {
        const auto suppressComposite = [&](const char* reason) {
            if (auto composite = dependentComposite.lock()) {
                composite->setEnabled(false);
                Log::Error(Event::Render, composite->getName() + ": exterior glow tile clipping failed: " + reason);
            } else {
                Log::Error(Event::Render, std::string("exterior glow tile clipping failed: ") + reason);
            }
        };
        try {
            createPass();
#if MLN_RENDER_BACKEND_OPENGL
            const bool hasStencil = parameters.renderTargetHasStencilBuffer;
#elif MLN_RENDER_BACKEND_METAL
            const auto& descriptor = offscreenTexture->getResource<mtl::RenderableResource>().getRenderPassDescriptor();
            const bool hasStencil = descriptor && descriptor->stencilAttachment()->texture() &&
                                    static_cast<mtl::RenderPass&>(*parameters.renderPass).getMetalEncoder();
#else
            constexpr bool hasStencil = false;
#endif
            if (!hasStencil || !requiredStencilTiles || requiredStencilTiles->empty() ||
                requiredStencilTiles->size() > PaintParameters::maxStencilValue ||
                !parameters.renderTileClippingMasks(requiredStencilTiles)) {
                suppressComposite("could not prepare stencil masks");
                parameters.renderPass.reset();
                parameters.encoder->present(*offscreenTexture);
                return;
            }
        } catch (const std::runtime_error& error) {
            parameters.renderPass.reset();
            suppressComposite(error.what());
            return;
        }
    } else {
        createPass();
    }

    // Line drawables (line-glow-radius) read the global paint parameters, like in the main pass.
    parameters.context.bindGlobalUniformBuffers(*parameters.renderPass);

    const gfx::ScissorRect prevScissorRect = parameters.scissorRect;
    const auto& size = getTexture()->getSize();
    parameters.scissorRect = {.x = 0, .y = 0, .width = size.width, .height = size.height};

    // Run layer tweakers to update any dynamic elements
    parameters.currentLayer = 0;
    visitLayerGroups([&](LayerGroupBase& layerGroup) {
        layerGroup.runTweakers(renderTree, parameters);
        parameters.currentLayer++;
    });

    // draw layer groups, opaque pass
    parameters.pass = RenderPass::Opaque;
    parameters.depthRangeSize = 1 -
                                (numLayerGroups() + 2) * PaintParameters::numSublayers * PaintParameters::depthEpsilon;

    parameters.currentLayer = 0;
    visitLayerGroupsReversed([&](LayerGroupBase& layerGroup) {
        layerGroup.render(orchestrator, parameters);
        parameters.currentLayer++;
    });

    // draw layer groups, translucent pass
    parameters.pass = RenderPass::Translucent;
    parameters.depthRangeSize = 1 -
                                (numLayerGroups() + 2) * PaintParameters::numSublayers * PaintParameters::depthEpsilon;

    parameters.currentLayer = static_cast<uint32_t>(numLayerGroups()) - 1;
    visitLayerGroups([&](LayerGroupBase& layerGroup) {
        layerGroup.render(orchestrator, parameters);
        if (parameters.currentLayer > 0) {
            parameters.currentLayer--;
        }
    });

    parameters.context.unbindGlobalUniformBuffers(*parameters.renderPass);
    parameters.renderPass.reset();
    parameters.encoder->present(*offscreenTexture);

    parameters.scissorRect = prevScissorRect;
}

} // namespace mln
