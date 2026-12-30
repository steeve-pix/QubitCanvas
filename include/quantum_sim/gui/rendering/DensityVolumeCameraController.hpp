#pragma once

#include "quantum_sim/gui/rendering/DensityVolumeMath.hpp"

namespace quantum_sim::gui::density_volume {
    /**
     * Orbit camera for the complete density stack and floor field.
     */
    class CameraController {
    public:
        /**
         * Frames a new scene and stores that composition as the reset view.
         *
         * The orbit distance is solved from the projected corners of the
         * complete bounds, camera angle, field of view, and viewport aspect.
         *
         * @param minimum Minimum corner of the complete scene.
         * @param maximum Maximum corner of the complete scene.
         * @param viewportAspect Physical viewport width divided by height.
         * @param floorField True when framing the height-field presentation.
         */
        void frameScene(
            const Vector3 &minimum,
            const Vector3 &maximum,
            float viewportAspect,
            bool floorField = false
        );

        /**
         * Refreshes scene-aware framing, reset, and clipping bounds.
         *
         * Stack framing uses the full planned history. Manual orientation,
         * pan and relative zoom persist as the volume changes size.
         *
         * @param minimum Minimum corner of the complete scene.
         * @param maximum Maximum corner of the complete scene.
         * @param viewportAspect Physical viewport width divided by height.
         * @param floorField True when framing the height-field presentation.
         */
        void updateSceneBounds(
            const Vector3 &minimum,
            const Vector3 &maximum,
            float viewportAspect,
            bool floorField = false
        ) noexcept;

        /**
         * Advances current camera values toward their input targets.
         *
         * @param deltaTime Frame duration in seconds.
         */
        void update(float deltaTime) noexcept;

        /**
         * Orbits around the current focus.
         *
         * @param deltaX Horizontal mouse delta in pixels.
         * @param deltaY Vertical mouse delta in pixels.
         */
        void orbit(float deltaX, float deltaY) noexcept;

        /**
         * Pans in the camera plane using logical viewport coordinates.
         *
         * @param deltaX Horizontal mouse delta in pixels.
         * @param deltaY Vertical mouse delta in pixels.
         * @param viewportHeight Height in the same units as the mouse deltas.
         */
        void pan(float deltaX, float deltaY, float viewportHeight = 720.0F);

        /**
         * Adjusts optical zoom with the mouse wheel.
         *
         * @param wheelDelta Positive values move toward the scene.
         */
        void zoom(float wheelDelta) noexcept;

        /**
         * Restores the most recent frameScene() composition.
         */
        void reset() noexcept;

        /**
         * Computes the current right-handed view matrix.
         */
        [[nodiscard]] Matrix4 viewMatrix() const;

        /**
         * Computes a perspective projection with scene-aware clip planes.
         *
         * @param width Viewport width in physical pixels.
         * @param height Viewport height in physical pixels.
         */
        [[nodiscard]] Matrix4 projectionMatrix(int width, int height) const;

        /**
         * Reports whether frameScene() has initialized the controller.
         */
        [[nodiscard]] bool isFramed() const noexcept;

        /**
         * Returns the current eye-to-target orbit distance.
         */
        [[nodiscard]] float orbitDistance() const noexcept;

    private:
        float yawDegrees_{-40.0F};
        float pitchDegrees_{20.0F};
        float distance_{20.0F};
        Vector3 target_{};

        Vector3 minimum_{};
        Vector3 maximum_{};
        Vector3 center_{};
        Vector3 panOffset_{};
        float aspect_{1.0F};
        float launchYawDegrees_{};
        float launchPitchDegrees_{};
        float zoomScale_{1.0F};
        float sceneRadius_{1.0F};
        bool manualAngle_{false};
        float fieldOfView_{46.0F};
        float fitPadding_{1.0F};
        float requestedZoom_{1.0F};

        [[nodiscard]] float fitDistance() const noexcept;
        bool framed_{false};
    };
}
