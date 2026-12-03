#include <mln/gfx/context.hpp>
#include <mln/gfx/offscreen_texture.hpp>
#include <mln/renderer/render_target.hpp>

namespace mln::gfx {
gfx::ContextObserver Context::nullObserver;

std::unique_ptr<OffscreenTexture> Context::createOffscreenTextureWithStencil(Size, TextureChannelDataType) {
    return {};
}

RenderTargetPtr Context::createStencilRenderTarget(Size size, TextureChannelDataType type) {
    auto texture = createOffscreenTextureWithStencil(size, type);
    if (!texture) return {};
    return std::make_shared<RenderTarget>(*this, std::move(texture));
}
} // namespace mln::gfx
