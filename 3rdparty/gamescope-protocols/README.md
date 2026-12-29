# gamescope-protocols

Client code of four Wayland protocols, for direct flips under gamescope (`src/graphics/presentation/window/gamescopeDirect.cpp`).
Generated with `wayland-scanner` 1.26.0 (`client-header`, `private-code`) from:

| files | protocol | from |
| --- | --- | --- |
| `gamescope-swapchain*` | `gamescope_swapchain_factory_v2`, `gamescope_swapchain` | gamescope 3.17.1, `protocol/gamescope-swapchain.xml` |
| `linux-dmabuf-v1*` | `zwp_linux_dmabuf_v1` | wayland-protocols, `linux-dmabuf-v1` |
| `linux-drm-syncobj-v1*` | `wp_linux_drm_syncobj_manager_v1` | wayland-protocols, `linux-drm-syncobj-v1` |
| `presentation-time*` | `wp_presentation` | wayland-protocols, `presentation-time` |

The licence of each protocol (MIT) is at the top of its files. gamescope's protocol is private to gamescope and may change:
Kyty checks its version when it starts and presents through Vulkan without it.
