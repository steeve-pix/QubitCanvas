#include "quantum_sim/gui/rendering/DensityVolumeCameraController.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>

namespace quantum_sim::gui::density_volume {
    namespace {
        constexpr float stackFieldOfView = 26.0F;
        constexpr float floorFieldOfView = 46.0F;

        [[nodiscard]] float radians(const float degrees) noexcept {
            return degrees *
                   std::numbers::pi_v<float> /
                   180.0F;
        }

        [[nodiscard]] Vector3 boundsCenter(
            const Vector3 &minimum,
            const Vector3 &maximum
        ) noexcept {
            return (minimum + maximum) * 0.5F;
        }

        [[nodiscard]] float fittedOrbitDistance(
            const Vector3 &minimum,
            const Vector3 &maximum,
            const Vector3 &center,
            const float yawDegrees,
            const float pitchDegrees,
            const float viewportAspect,
            const float verticalFieldOfViewDegrees
        ) noexcept {
            const float yaw =
                    radians(yawDegrees);

            const float pitch =
                    radians(pitchDegrees);

            const float cosineYaw =
                    std::cos(yaw);

            const float sineYaw =
                    std::sin(yaw);

            const float cosinePitch =
                    std::cos(pitch);

            const float sinePitch =
                    std::sin(pitch);

            const Vector3 forward{
                -cosineYaw * cosinePitch,
                -sinePitch,
                -sineYaw * cosinePitch
            };

            const Vector3 right{
                sineYaw,
                0.0F,
                -cosineYaw
            };

            const Vector3 up{
                -cosineYaw * sinePitch,
                cosinePitch,
                -sineYaw * sinePitch
            };

            const float tangentHalfVertical =
                    std::tan(
                        radians(verticalFieldOfViewDegrees) *
                        0.5F
                    );

            const float tangentHalfHorizontal =
                    tangentHalfVertical *
                    std::max(viewportAspect, 0.1F);

            const std::array<Vector3, 8U> corners{
                Vector3{minimum.x, minimum.y, minimum.z},
                Vector3{minimum.x, minimum.y, maximum.z},
                Vector3{minimum.x, maximum.y, minimum.z},
                Vector3{minimum.x, maximum.y, maximum.z},
                Vector3{maximum.x, minimum.y, minimum.z},
                Vector3{maximum.x, minimum.y, maximum.z},
                Vector3{maximum.x, maximum.y, minimum.z},
                Vector3{maximum.x, maximum.y, maximum.z}
            };

            float requiredDistance{};

            for (const Vector3 &corner : corners) {
                const Vector3 relative =
                        corner - center;

                const float depthOffset =
                        dot(relative, forward);

                requiredDistance =
                        std::max({
                            requiredDistance,
                            std::abs(dot(relative, right)) /
                                tangentHalfHorizontal -
                                depthOffset,
                            std::abs(dot(relative, up)) /
                                tangentHalfVertical -
                                depthOffset
                        });
            }

            const float radius =
                    length(maximum - minimum) * 0.5F;

            return std::max(
                requiredDistance +
                    radius * 0.08F +
                    0.2F,
                3.2F
            );
        }
    }

    void CameraController::frameScene(
        const Vector3 &minimum,
        const Vector3 &maximum,
        const float viewportAspect,
        const bool floorField
    ) {
        updateSceneBounds(
            minimum,
            maximum,
            viewportAspect,
            floorField
        );
        reset();
        framed_ = true;
    }

    void CameraController::updateSceneBounds(
        const Vector3 &minimum,
        const Vector3 &maximum,
        const float viewportAspect,
        const bool floorField
    ) noexcept {
        const Vector3 safeMinimum{
            std::min(minimum.x, maximum.x),
            std::min(minimum.y, maximum.y),
            std::min(minimum.z, maximum.z)
        };

        const Vector3 safeMaximum{
            std::max(minimum.x, maximum.x),
            std::max(minimum.y, maximum.y),
            std::max(minimum.z, maximum.z)
        };

        minimum_ = safeMinimum;
        maximum_ = safeMaximum;
        aspect_ = std::max(viewportAspect, 0.1F);
        fieldOfView_ = floorField ? floorFieldOfView : stackFieldOfView;
        fitPadding_ = floorField ? 1.08F : 1.24F;
        center_ = boundsCenter(minimum_, maximum_);
        const Vector3 extent = maximum_ - minimum_;
        sceneRadius_ = std::max(length(extent) * 0.5F, 1.0F);

        // Choose the angle from the full circuit depth once per layout.
        // Playback changes the visible prefix, never the orbit target.
        const float depthRatio = extent.x / std::max(extent.z, 0.1F);
        const float turn = std::clamp((depthRatio - 0.1F) / 2.8F, 0.0F, 1.0F);
        launchYawDegrees_ = floorField ? 42.0F : 6.0F + 42.0F * turn;
        launchPitchDegrees_ = floorField ? 46.0F : 5.0F + 10.0F * turn;
    }

    float CameraController::fitDistance() const noexcept {
        const float fit = fittedOrbitDistance(
            minimum_, maximum_, center_, yawDegrees_, pitchDegrees_, aspect_, fieldOfView_
        );
        return fit * fitPadding_;
    }

    void CameraController::update(const float deltaTime) noexcept {
        const float dt = std::clamp(deltaTime, 0.0F, 0.1F);
        const float blend = 1.0F - std::exp(-10.0F * dt);
        const Vector3 destination = center_ + panOffset_;
        // Large seeks and restarts should never fly through the volume.
        const bool seek = length(destination - target_) > sceneRadius_ * 0.35F;
        const float follow = seek ? 1.0F : blend;
        if (!manualAngle_) {
            yawDegrees_ += (launchYawDegrees_ - yawDegrees_) * follow;
            pitchDegrees_ += (launchPitchDegrees_ - pitchDegrees_) * follow;
        }
        target_ = target_ + (destination - target_) * follow;

        const float fit = fitDistance();
        const float dolly = seek ? 1.0F : 1.0F - std::exp(-16.0F * dt);
        distance_ += (fit - distance_) * dolly;
        distance_ = std::max(distance_, fit / 1.08F);
        zoomScale_ += (requestedZoom_ - zoomScale_) * dolly;
    }

    void CameraController::orbit(const float deltaX, const float deltaY) noexcept {
        manualAngle_ = true;
        yawDegrees_ = std::remainder(yawDegrees_ + deltaX * 0.25F, 360.0F);
        pitchDegrees_ = std::clamp(pitchDegrees_ + deltaY * 0.25F, -89.0F, 89.0F);
    }

    void CameraController::pan(
        const float deltaX,
        const float deltaY,
        const float viewportHeight
    ) {
        manualAngle_ = true;
        const Matrix4 view = viewMatrix();
        const Vector3 right{view[0], view[4], view[8]};
        const Vector3 up{view[1], view[5], view[9]};
        const float unitsPerPixel = 2.0F * distance_ *
            std::tan(radians(fieldOfView_) * 0.5F) * zoomScale_ / std::max(viewportHeight, 1.0F);
        const Vector3 displacement = (up * deltaY - right * deltaX) * unitsPerPixel;
        panOffset_ = panOffset_ + displacement;
        target_ = target_ + displacement;
    }

    void CameraController::zoom(const float wheelDelta) noexcept {
        manualAngle_ = true;
        requestedZoom_ = std::clamp(requestedZoom_ * std::exp(-0.12F * wheelDelta), 0.12F, 4.0F);
    }

    void CameraController::reset() noexcept {
        yawDegrees_ = launchYawDegrees_;
        pitchDegrees_ = launchPitchDegrees_;
        target_ = center_;
        distance_ = fitDistance();
        panOffset_ = {};
        zoomScale_ = 1.0F;
        requestedZoom_ = 1.0F;
        manualAngle_ = false;
    }

    Matrix4 CameraController::viewMatrix() const {
        const float yaw =
                radians(yawDegrees_);

        const float pitch =
                radians(pitchDegrees_);

        const Vector3 offset{
            distance_ * std::cos(yaw) * std::cos(pitch),
            distance_ * std::sin(pitch),
            distance_ * std::sin(yaw) * std::cos(pitch)
        };

        return lookAtMatrix(
            target_ + offset,
            target_,
            Vector3{0.0F, 1.0F, 0.0F}
        );
    }

    Matrix4 CameraController::projectionMatrix(
        const int width,
        const int height
    ) const {
        const float aspect =
                height > 0
                    ? static_cast<float>(width) /
                      static_cast<float>(height)
                    : 1.0F;

        const float farPlane =
                std::max(
                    100.0F,
                    distance_ + sceneRadius_ * 8.0F
                );

        // Optical zoom keeps the eye outside the stack, even at maximum magnification.
        const float fov = 2.0F * std::atan(std::tan(radians(fieldOfView_) * 0.5F) * zoomScale_);
        return perspectiveMatrix(
            fov,
            aspect,
            0.05F,
            farPlane
        );
    }

    bool CameraController::isFramed() const noexcept {
        return framed_;
    }

    float CameraController::orbitDistance() const noexcept {
        return distance_;
    }
}
