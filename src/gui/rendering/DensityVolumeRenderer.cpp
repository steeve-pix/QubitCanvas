#include "quantum_sim/gui/rendering/DensityVolumeRenderer.hpp"

#include <glad/gl.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <limits>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

namespace quantum_sim::gui::density_volume {
    namespace {
        /**
         * One vertex in the low-profile beveled reference plinth.
         */
        struct ReferenceSurfaceVertex {
            float position[3]{};
            float normal[3]{};
        };

        void bindInstanceAttributes(const unsigned int buffer) {
            glBindBuffer(GL_ARRAY_BUFFER, buffer);
            const auto attribute = [](unsigned int location, int components, std::size_t offset) {
                glVertexAttribPointer(location, components, GL_FLOAT, GL_FALSE, sizeof(VoxelInstance),
                                      reinterpret_cast<const void *>(offset));
                glEnableVertexAttribArray(location);
                glVertexAttribDivisor(location, 1);
            };
            attribute(2, 3, offsetof(VoxelInstance, center));
            attribute(3, 3, offsetof(VoxelInstance, size));
            attribute(4, 3, offsetof(VoxelInstance, color));
            // The material triple contains magnitude, layer and picking ID.
            attribute(5, 3, offsetof(VoxelInstance, magnitude));
            attribute(6, 1, offsetof(VoxelInstance, gateAccent));
        }

        [[nodiscard]] unsigned int compileShader(
            const unsigned int shaderType,
            const char *source,
            const char *label
        ) {
            const unsigned int shader =
                    glCreateShader(shaderType);

            glShaderSource(shader, 1, &source, nullptr);
            glCompileShader(shader);

            int compiled{};
            glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);

            if (compiled == GL_TRUE) {
                return shader;
            }

            int logLength{};
            glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &logLength);

            std::string log(
                static_cast<std::size_t>(std::max(logLength, 1)),
                '\0'
            );

            glGetShaderInfoLog(
                shader,
                logLength,
                nullptr,
                log.data()
            );

            glDeleteShader(shader);

            throw std::runtime_error{
                std::string{"Failed to compile "} + label + ": " + log
            };
        }

        [[nodiscard]] unsigned int createProgram(
            const char *vertexSource,
            const char *fragmentSource,
            const char *label
        ) {
            const unsigned int vertexShader =
                    compileShader(
                        GL_VERTEX_SHADER,
                        vertexSource,
                        label
                    );

            unsigned int fragmentShader{};
            unsigned int program{};

            try {
                fragmentShader =
                        compileShader(
                            GL_FRAGMENT_SHADER,
                            fragmentSource,
                            label
                        );

                program =
                        glCreateProgram();

                glAttachShader(program, vertexShader);
                glAttachShader(program, fragmentShader);
                glLinkProgram(program);

                int linked{};
                glGetProgramiv(program, GL_LINK_STATUS, &linked);

                if (linked != GL_TRUE) {
                    int logLength{};
                    glGetProgramiv(
                        program,
                        GL_INFO_LOG_LENGTH,
                        &logLength
                    );

                    std::string log(
                        static_cast<std::size_t>(
                            std::max(logLength, 1)
                        ),
                        '\0'
                    );

                    glGetProgramInfoLog(
                        program,
                        logLength,
                        nullptr,
                        log.data()
                    );

                    throw std::runtime_error{
                        std::string{"Failed to link "} +
                        label +
                        ": " +
                        log
                    };
                }
            } catch (...) {
                if (program != 0U) {
                    glDeleteProgram(program);
                }

                glDeleteShader(vertexShader);

                if (fragmentShader != 0U) {
                    glDeleteShader(fragmentShader);
                }

                throw;
            }

            glDeleteShader(vertexShader);
            glDeleteShader(fragmentShader);
            return program;
        }

        void requireUniform(
            const int location,
            const char *name
        ) {
            if (location < 0) {
                throw std::runtime_error{
                    std::string{
                        "Density Volume shader uniform is unavailable: "
                    } +
                    name
                };
            }
        }
    }

    void Renderer::initialize() {
        if (initialized_) {
            return;
        }

        try {
            voxelGeometry_ =
                    VoxelGeometryBuilder::buildRoundedCube();

            floorColumnGeometry_ =
                    VoxelGeometryBuilder::buildRoundedTopColumn();

            createScenePrograms();
            createPostProcessPrograms();
            createVoxelBuffers();
            createGhostBuffers();
            createGridBuffers();
            createPostProcessVertexArray();

            glGenFramebuffers(1, &framebuffer_);
            glGenFramebuffers(1, &compositeFramebuffer_);
            glGenFramebuffers(2, blurFramebuffers_);
            glGenTextures(1, &colorTexture_);
            glGenTextures(1, &sceneColorTexture_);
            glGenTextures(1, &brightTexture_);
            glGenTextures(1, &pickTexture_);
            glGenTextures(2, blurTextures_);
            glGenRenderbuffers(1, &depthStencilBuffer_);
            initialized_ = true;
        } catch (...) {
            shutdown();
            throw;
        }
    }

    bool Renderer::updateScene(
        const DensityStack &stack,
        const std::size_t selectedLayer,
        const VisualizationMode mode,
        const SceneViewOptions &options
    ) {
        if (!initialized_) {
            throw std::runtime_error{
                "Density Volume renderer is not initialized."
            };
        }

        const bool historyChanged =
                sceneFingerprint_ != stack.fingerprint ||
                !sceneMode_.has_value() ||
                sceneMode_.value() != mode ||
                sceneViewOptions_ != options;

        if (stack.layers.empty()) {
            const bool changed =
                    historyChanged ||
                    !scene_.voxels.empty() ||
                    sceneSelectedLayer_.has_value();

            if (!changed) {
                return false;
            }

            scene_ = InstanceScene{};
            uploadInstances();
            visibleInstanceCount_ = 0;
            visibleGhostCount_ = 0;
            sceneFingerprint_ = stack.fingerprint;
            sceneSelectedLayer_.reset();
            sceneMode_ = mode;
            sceneViewOptions_ = options;
            return true;
        }

        const std::size_t safeSelectedLayer =
                std::min(
                    selectedLayer,
                    stack.layers.size() - 1U
                );

        const bool selectionChanged = sceneSelectedLayer_ != safeSelectedLayer;
        if (!historyChanged && !selectionChanged) {
            return false;
        }

        // Only ordinary stack playback can reuse the complete history buffer.
        const bool fullHistory = mode == VisualizationMode::LayerStack &&
                                 !options.isolateSelectedLayer && !options.comparisonLayer;
        if (historyChanged || !fullHistory) {
            scene_ = SceneBuilder::build(stack, safeSelectedLayer, mode, options);
            uploadInstances();
        }

        const auto solids = fullHistory ? scene_.layerEndInstanceCounts.at(safeSelectedLayer)
                                        : scene_.voxels.size();
        const auto ghosts = fullHistory ? scene_.layerEndGhostCounts.at(safeSelectedLayer)
                                        : scene_.ghostVoxels.size();
        constexpr auto limit = static_cast<std::size_t>(std::numeric_limits<int>::max());
        if (solids > limit || ghosts > limit) {
            throw std::runtime_error{"Density Volume instance count exceeds OpenGL limits."};
        }
        visibleInstanceCount_ = static_cast<int>(solids);
        visibleGhostCount_ = static_cast<int>(ghosts);

        sceneFingerprint_ = stack.fingerprint;
        sceneSelectedLayer_ = safeSelectedLayer;
        sceneMode_ = mode;
        sceneViewOptions_ = options;
        return true;
    }

    void Renderer::render(
        const int width,
        const int height,
        const std::size_t selectedLayer,
        const float heatAmount,
        const float animationTime,
        const CameraController &camera
    ) {
        if (!initialized_) {
            throw std::runtime_error{
                "Density Volume renderer is not initialized."
            };
        }

        const int safeWidth =
                std::max(width, 1);

        const int safeHeight =
                std::max(height, 1);

        if (
            safeWidth != framebufferWidth_ ||
            safeHeight != framebufferHeight_
        ) {
            resizeFramebuffer(safeWidth, safeHeight);
        }

        int previousFramebuffer{};
        int previousViewport[4]{};

        glGetIntegerv(
            GL_FRAMEBUFFER_BINDING,
            &previousFramebuffer
        );

        glGetIntegerv(
            GL_VIEWPORT,
            previousViewport
        );

        glBindFramebuffer(GL_FRAMEBUFFER, framebuffer_);
        glViewport(0, 0, safeWidth, safeHeight);

        const bool floorField = sceneMode_ == VisualizationMode::FloorField;
        constexpr std::array<float, 4U> clearFloor{0.0018F, 0.0045F, 0.0110F, 1.0F};
        constexpr std::array<float, 4U> clearBlack{
            0.0F,
            0.0F,
            0.0F,
            1.0F
        };

        constexpr std::array<unsigned int, 4U> clearPick{
            0U,
            0U,
            0U,
            0U
        };

        glClearBufferfv(
            GL_COLOR,
            0,
            (floorField ? clearFloor : clearBlack).data()
        );

        glClearBufferuiv(
            GL_COLOR,
            1,
            clearPick.data()
        );

        glClearBufferfv(
            GL_COLOR,
            2,
            clearBlack.data()
        );

        glClear(
            GL_DEPTH_BUFFER_BIT |
            GL_STENCIL_BUFFER_BIT
        );

        glEnable(GL_DEPTH_TEST);
        glDepthFunc(GL_LESS);
        glDepthMask(GL_TRUE);
        glDisable(GL_BLEND);

        const Matrix4 view =
                camera.viewMatrix();

        const Matrix4 projection =
                camera.projectionMatrix(
                    safeWidth,
                    safeHeight
                );

        if (floorField) {
            glDisable(GL_CULL_FACE);
            glUseProgram(gridShaderProgram_);
            glUniformMatrix4fv(gridViewUniform_, 1, GL_FALSE, view.data());
            glUniformMatrix4fv(gridProjectionUniform_, 1, GL_FALSE, projection.data());
            glUniform1f(gridExtentUniform_, scene_.floorSpan * 0.78F);
            glUniform1f(gridMatrixSpanUniform_, scene_.floorSpan);
            glUniform1f(gridAnimationTimeUniform_, animationTime);
            glBindVertexArray(gridVertexArray_);
            glDrawElements(GL_TRIANGLES, gridIndexCount_, GL_UNSIGNED_INT, nullptr);
        }

        if (visibleInstanceCount_ > 0) {
            glEnable(GL_CULL_FACE);
            glCullFace(GL_BACK);
            glFrontFace(GL_CCW);
            glUseProgram(voxelShaderProgram_);

            glUniformMatrix4fv(
                voxelViewUniform_,
                1,
                GL_FALSE,
                view.data()
            );

            glUniformMatrix4fv(
                voxelProjectionUniform_,
                1,
                GL_FALSE,
                projection.data()
            );

            glUniform1f(
                voxelSelectedLayerUniform_,
                static_cast<float>(selectedLayer)
            );

            glUniform1f(
                voxelHeatUniform_,
                std::clamp(
                    heatAmount / 0.78F,
                    0.45F,
                    1.70F
                )
            );

            glUniform1f(
                voxelTopRoundedColumnsUniform_,
                floorField
                    ? 1.0F
                    : 0.0F
            );

            glBindVertexArray(
                floorField
                    ? floorColumnVertexArray_
                    : voxelVertexArray_
            );

            glDrawElementsInstanced(
                GL_TRIANGLES,
                floorField
                    ? floorColumnIndexCount_
                    : cubeIndexCount_,
                GL_UNSIGNED_INT,
                nullptr,
                visibleInstanceCount_
            );
        }

        if (visibleGhostCount_ > 0) {
            glDisable(GL_CULL_FACE);
            glEnable(GL_BLEND);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            glDepthMask(GL_FALSE);
            glUseProgram(ghostShaderProgram_);

            glUniformMatrix4fv(
                ghostViewUniform_,
                1,
                GL_FALSE,
                view.data()
            );

            glUniformMatrix4fv(
                ghostProjectionUniform_,
                1,
                GL_FALSE,
                projection.data()
            );

            glUniform1f(
                ghostSelectedLayerUniform_,
                static_cast<float>(selectedLayer)
            );

            glUniform1i(ghostFloorFieldUniform_, floorField ? 1 : 0);

            glBindVertexArray(ghostVertexArray_);
            if (!floorField) {
                // Zero-density basis pairs still participate in the active gate.
                glDepthMask(GL_TRUE);
                glUniform1i(ghostAccentPassUniform_, 1);
                glDrawElementsInstanced(
                    GL_TRIANGLES,
                    36,
                    GL_UNSIGNED_INT,
                    reinterpret_cast<const void *>(24U * sizeof(std::uint32_t)),
                    visibleGhostCount_
                );
                glDepthMask(GL_FALSE);
            }
            glUniform1i(ghostAccentPassUniform_, 0);
            glDrawElementsInstanced(
                GL_LINES,
                24,
                GL_UNSIGNED_INT,
                nullptr,
                visibleGhostCount_
            );

            glDepthMask(GL_TRUE);
            glDisable(GL_BLEND);
        }

        renderPostProcess(
            safeWidth,
            safeHeight
        );

        glBindVertexArray(0);
        glUseProgram(0);
        glBindFramebuffer(
            GL_FRAMEBUFFER,
            static_cast<unsigned int>(previousFramebuffer)
        );

        glViewport(
            previousViewport[0],
            previousViewport[1],
            previousViewport[2],
            previousViewport[3]
        );
    }

    std::optional<Selection> Renderer::pick(
        const int x,
        const int y
    ) const {
        if (
            !initialized_ ||
            x < 0 ||
            y < 0 ||
            x >= framebufferWidth_ ||
            y >= framebufferHeight_
        ) {
            return std::nullopt;
        }

        int previousReadFramebuffer{};
        glGetIntegerv(
            GL_READ_FRAMEBUFFER_BINDING,
            &previousReadFramebuffer
        );

        glBindFramebuffer(
            GL_READ_FRAMEBUFFER,
            framebuffer_
        );

        glReadBuffer(GL_COLOR_ATTACHMENT1);

        unsigned int pickId{};
        glReadPixels(
            x,
            y,
            1,
            1,
            GL_RED_INTEGER,
            GL_UNSIGNED_INT,
            &pickId
        );

        glBindFramebuffer(
            GL_READ_FRAMEBUFFER,
            static_cast<unsigned int>(
                previousReadFramebuffer
            )
        );

        if (
            pickId == 0U ||
            pickId > scene_.pickRecords.size()
        ) {
            return std::nullopt;
        }

        return scene_.pickRecords.at(pickId - 1U);
    }

    void Renderer::shutdown() noexcept {
        if (depthStencilBuffer_ != 0U) {
            glDeleteRenderbuffers(
                1,
                &depthStencilBuffer_
            );
        }

        glDeleteTextures(1, &colorTexture_);
        glDeleteTextures(1, &sceneColorTexture_);
        glDeleteTextures(1, &brightTexture_);
        glDeleteTextures(1, &pickTexture_);
        glDeleteTextures(2, blurTextures_);
        glDeleteFramebuffers(1, &framebuffer_);
        glDeleteFramebuffers(1, &compositeFramebuffer_);
        glDeleteFramebuffers(2, blurFramebuffers_);
        glDeleteVertexArrays(1, &postProcessVertexArray_);
        glDeleteVertexArrays(1, &gridVertexArray_);
        glDeleteBuffers(1, &gridVertexBuffer_);
        glDeleteBuffers(1, &gridIndexBuffer_);
        glDeleteVertexArrays(1, &voxelVertexArray_);
        glDeleteBuffers(1, &voxelVertexBuffer_);
        glDeleteBuffers(1, &voxelIndexBuffer_);
        glDeleteVertexArrays(1, &floorColumnVertexArray_);
        glDeleteBuffers(1, &floorColumnVertexBuffer_);
        glDeleteBuffers(1, &floorColumnIndexBuffer_);
        glDeleteBuffers(1, &instanceBuffer_);
        glDeleteVertexArrays(1, &ghostVertexArray_);
        glDeleteBuffers(1, &ghostVertexBuffer_);
        glDeleteBuffers(1, &ghostIndexBuffer_);
        glDeleteBuffers(1, &ghostInstanceBuffer_);
        glDeleteProgram(voxelShaderProgram_);
        glDeleteProgram(ghostShaderProgram_);
        glDeleteProgram(gridShaderProgram_);
        glDeleteProgram(blurShaderProgram_);
        glDeleteProgram(compositeShaderProgram_);

        voxelVertexArray_ = 0U;
        voxelVertexBuffer_ = 0U;
        voxelIndexBuffer_ = 0U;
        floorColumnVertexArray_ = 0U;
        floorColumnVertexBuffer_ = 0U;
        floorColumnIndexBuffer_ = 0U;
        instanceBuffer_ = 0U;
        ghostVertexArray_ = 0U;
        ghostVertexBuffer_ = 0U;
        ghostIndexBuffer_ = 0U;
        ghostInstanceBuffer_ = 0U;
        gridVertexArray_ = 0U;
        gridVertexBuffer_ = 0U;
        gridIndexBuffer_ = 0U;
        voxelShaderProgram_ = 0U;
        ghostShaderProgram_ = 0U;
        gridShaderProgram_ = 0U;
        blurShaderProgram_ = 0U;
        compositeShaderProgram_ = 0U;
        postProcessVertexArray_ = 0U;
        framebuffer_ = 0U;
        colorTexture_ = 0U;
        sceneColorTexture_ = 0U;
        brightTexture_ = 0U;
        pickTexture_ = 0U;
        depthStencilBuffer_ = 0U;
        blurFramebuffers_[0] = 0U;
        blurFramebuffers_[1] = 0U;
        blurTextures_[0] = 0U;
        blurTextures_[1] = 0U;
        compositeFramebuffer_ = 0U;
        framebufferWidth_ = 0;
        framebufferHeight_ = 0;
        cubeIndexCount_ = 0;
        floorColumnIndexCount_ = 0;
        gridIndexCount_ = 0;
        visibleInstanceCount_ = 0;
        visibleGhostCount_ = 0;
        instanceCapacity_ = 0U;
        ghostInstanceCapacity_ = 0U;
        sceneFingerprint_ = 0U;
        sceneSelectedLayer_.reset();
        sceneMode_.reset();
        sceneViewOptions_ = SceneViewOptions{};
        scene_ = InstanceScene{};
        voxelGeometry_ = VoxelGeometry{};
        floorColumnGeometry_ = VoxelGeometry{};
        initialized_ = false;
    }

    unsigned int Renderer::colorTexture() const noexcept {
        return colorTexture_;
    }

    Vector3 Renderer::framingMinimum() const noexcept {
        return scene_.framingMinimum;
    }

    Vector3 Renderer::framingMaximum() const noexcept {
        return scene_.framingMaximum;
    }

    void Renderer::createScenePrograms() {
        constexpr const char *voxelVertexShader = R"glsl(
#version 330 core
layout(location = 0) in vec3 aPosition;
layout(location = 1) in vec3 aNormal;
layout(location = 2) in vec3 aInstanceCenter;
layout(location = 3) in vec3 aInstanceSize;
layout(location = 4) in vec3 aInstanceColor;
layout(location = 5) in vec3 aInstanceMaterial;
layout(location = 6) in float aInstanceAccent;

uniform mat4 uView;
uniform mat4 uProjection;
uniform float uTopRoundedColumns;

out vec3 vWorldPosition;
out vec3 vViewPosition;
out vec3 vNormal;
out vec3 vLocalPosition;
out vec3 vColor;
flat out vec3 vMaterial;
flat out float vAccent;

void main() {
    vec3 safeSize = max(aInstanceSize, vec3(0.001));
    vec3 roundedNormal = normalize(aNormal);
    vec3 worldPosition;

    if (uTopRoundedColumns > 0.5) {
        // Floor Field columns keep a square base and vertical walls. Only the
        // upper transition is reconstructed at a fixed world-space radius.
        const float unitRadius = 0.22;
        const float unitInnerExtent = 0.50 - unitRadius;
        float worldRadius =
            min(
                min(safeSize.x, safeSize.z) * unitRadius,
                safeSize.y * 0.5
            );
        bool roundedCap =
            aPosition.y > unitInnerExtent + 0.0001 ||
            roundedNormal.y > 0.0001;

        if (roundedCap) {
            vec3 unitNearest =
                aPosition -
                roundedNormal * unitRadius;
            vec2 worldInnerExtent =
                max(
                    safeSize.xz * 0.5 - vec2(worldRadius),
                    vec2(0.0005)
                );
            float normalizedY =
                clamp(
                    (unitNearest.y + 0.5) /
                    (unitInnerExtent + 0.5),
                    0.0,
                    1.0
                );
            vec3 worldNearest = vec3(
                unitNearest.x / unitInnerExtent *
                    worldInnerExtent.x,
                -safeSize.y * 0.5 +
                    normalizedY *
                    (safeSize.y - worldRadius),
                unitNearest.z / unitInnerExtent *
                    worldInnerExtent.y
            );

            worldPosition =
                aInstanceCenter +
                worldNearest +
                roundedNormal * worldRadius;
        } else {
            float normalizedY =
                clamp(
                    (aPosition.y + 0.5) /
                    (unitInnerExtent + 0.5),
                    0.0,
                    1.0
                );
            worldPosition = aInstanceCenter + vec3(
                aPosition.x * safeSize.x,
                -safeSize.y * 0.5 +
                    normalizedY *
                    (safeSize.y - worldRadius),
                aPosition.z * safeSize.z
            );
        }
    } else {
        // Layer Stack keeps the lower-detail softly rounded cube.
        const float unitRadius = 0.12;
        const float unitInnerExtent = 0.50 - unitRadius;
        float worldRadius =
            min(min(safeSize.x, safeSize.y), safeSize.z) *
            unitRadius;
        vec3 unitNearest =
            aPosition -
            roundedNormal * unitRadius;
        vec3 normalizedNearest =
            unitNearest /
            unitInnerExtent;
        vec3 worldInnerExtent =
            max(
                safeSize * 0.5 - vec3(worldRadius),
                vec3(0.0005)
            );

        worldPosition =
            aInstanceCenter +
            normalizedNearest * worldInnerExtent +
            roundedNormal * worldRadius;
    }

    vec4 viewPosition = uView * vec4(worldPosition, 1.0);

    vWorldPosition = worldPosition;
    vViewPosition = viewPosition.xyz;
    vNormal = uTopRoundedColumns < 0.5 ? mat3(uView) * roundedNormal : roundedNormal;
    vLocalPosition = aPosition;
    vColor = aInstanceColor;
    vMaterial = aInstanceMaterial;
    vAccent = aInstanceAccent;
    gl_Position = uProjection * viewPosition;
}
)glsl";

        constexpr const char *voxelFragmentShader = R"glsl(
#version 330 core
in vec3 vWorldPosition;
in vec3 vViewPosition;
in vec3 vNormal;
in vec3 vLocalPosition;
in vec3 vColor;
flat in vec3 vMaterial;
flat in float vAccent;

uniform float uSelectedLayer;
uniform float uHeat;
uniform float uTopRoundedColumns;

layout(location = 0) out vec4 sceneColor;
layout(location = 1) out uint pickColor;
layout(location = 2) out vec4 brightColor;

void main() {
    vec3 normal = normalize(vNormal);
    vec3 viewDirection = normalize(-vViewPosition);
    vec3 keyDirection = normalize(vec3(-0.38, 0.84, 0.40));
    vec3 fillDirection = normalize(vec3(0.58, 0.30, -0.76));

    float wrappedKey = clamp(
        (dot(normal, keyDirection) + 0.42) / 1.42,
        0.0,
        1.0
    );

    float fill = max(dot(normal, fillDirection), 0.0);
    float hemisphere = normal.y * 0.5 + 0.5;
    float viewFacing = max(dot(normal, viewDirection), 0.0);

    vec3 halfVector = normalize(keyDirection + viewDirection);
    float specular = pow(
        max(dot(normal, halfVector), 0.0),
        18.0
    );

    float selected = abs(vMaterial.y - uSelectedLayer) < 0.45
        ? 1.04
        : 0.94;

    float faceLight =
        0.82 +
        wrappedKey * 0.10 +
        fill * 0.025 +
        hemisphere * 0.045;

    vec3 base = max(vColor * uHeat, vec3(0.0005));

    // Preserve the bright density core without hiding the voxel's square top
    // and side faces. Only the physically rounded corner receives a soft falloff.
    float surfaceRadius = length(vLocalPosition);
    float densityCore =
        1.0 -
        smoothstep(0.68, 0.94, surfaceRadius);
    float fresnelRim = pow(1.0 - viewFacing, 1.65);
    float softBody =
        mix(0.88, 1.04, densityCore) *
        mix(1.0, 0.92, fresnelRim);

    vec3 highlight =
        mix(base, vec3(1.0, 0.72, 0.38), 0.30) *
        specular *
        (0.025 + vMaterial.x * 0.075);

    vec3 lit =
        base *
        faceLight *
        selected *
        softBody +
        base * (0.025 + vMaterial.x * 0.075) +
        highlight;

    if (uTopRoundedColumns < 0.5) {
        float age = vMaterial.y == 0.0 ? 0.0 : abs(vMaterial.y - uSelectedLayer);
        float facetLight = 0.55 + 0.45 * viewFacing;
        float historyFade = mix(0.54, 0.84, exp(-age * 0.24));
        vec3 accent = vAccent < 0.0 ? vec3(1.0, 0.42, 0.09) : vec3(0.055, 0.56, 1.0);
        float strength = age < 0.45 ? abs(vAccent) : 0.0;
        lit = base * facetLight * historyFade + accent * strength * uHeat;
    }

    sceneColor = vec4(lit, 1.0);
    pickColor = uint(vMaterial.z + 0.5);

    float luminance = dot(
        lit,
        vec3(0.2126, 0.7152, 0.0722)
    );
    float bloomMask = smoothstep(
        0.12,
        0.48,
        luminance
    );

    float bloomEnergy =
        (0.32 + vMaterial.x * 0.68) *
        mix(0.82, 1.0, densityCore);

    if (uTopRoundedColumns < 0.5) {
        bloomMask = smoothstep(0.018, 0.32, luminance);
        bloomEnergy = 0.78 + vMaterial.x * 0.45;
    }

    brightColor = vec4(
        lit * bloomMask * bloomEnergy,
        1.0
    );
}
)glsl";

        constexpr const char *ghostVertexShader = R"glsl(
#version 330 core
layout(location = 0) in vec3 aPosition;
layout(location = 2) in vec3 aInstanceCenter;
layout(location = 3) in vec3 aInstanceSize;
layout(location = 4) in vec3 aInstanceColor;
layout(location = 5) in vec3 aInstanceMaterial;
layout(location = 6) in float aInstanceAccent;
uniform bool uAccentPass;
uniform float uSelectedLayer;

uniform mat4 uView;
uniform mat4 uProjection;

out vec3 vColor;
flat out float vAccent;
flat out vec3 vMaterial;

void main() {
    vec3 worldPosition =
        aInstanceCenter +
        aPosition * max(aInstanceSize, vec3(0.001));

    vAccent = aInstanceAccent;
    vColor = aInstanceColor;
    vMaterial = aInstanceMaterial;
    gl_Position =
        uProjection *
        uView *
        vec4(worldPosition, 1.0);
    bool showAccent = vMaterial.y == 0.0 || abs(vMaterial.y - uSelectedLayer) < 0.45;
    if (uAccentPass && (!showAccent || vAccent == 0.0)) {
        gl_Position = vec4(2.0, 2.0, 2.0, 1.0);
    }
}
)glsl";

        constexpr const char *ghostFragmentShader = R"glsl(
#version 330 core
in vec3 vColor;
flat in float vAccent;
uniform bool uAccentPass;
flat in vec3 vMaterial;

uniform float uSelectedLayer;
uniform bool uFloorField;

layout(location = 0) out vec4 sceneColor;
layout(location = 1) out uint pickColor;
layout(location = 2) out vec4 brightColor;

void main() {
    if (uAccentPass) {
        vec3 accent = vAccent < 0.0 ? vec3(1.0, 0.42, 0.09) : vec3(0.055, 0.56, 1.0);
        sceneColor = vec4(accent * abs(vAccent) * 0.52, 1.0);
        brightColor = sceneColor;
        pickColor = uint(vMaterial.z + 0.5);
        return;
    }

    bool baseGrid = !uFloorField && vMaterial.y == 0.0;
    float selected = (baseGrid || abs(vMaterial.y - uSelectedLayer) < 0.45) ? 1.0 : 0.0;

    float alpha =
        uFloorField ? mix(0.18, 0.42, selected) : mix(0.035, 0.28, selected);

    vec3 color =
        vColor *
        mix(0.82, 1.45, selected);

    sceneColor = vec4(color, alpha);
    pickColor = uint(vMaterial.z + 0.5);
    brightColor = vec4(0.0, 0.0, 0.0, uFloorField ? 1.0 : 0.0);
}
)glsl";

        constexpr const char *gridVertexShader = R"glsl(
#version 330 core
layout(location = 0) in vec3 aPosition;
layout(location = 1) in vec3 aNormal;

uniform mat4 uView;
uniform mat4 uProjection;
uniform float uGridExtent;
out vec2 vNormalizedPosition;

out vec3 vWorldPosition;
out vec3 vNormal;

void main() {
    vec3 worldScale = vec3(max(uGridExtent, 0.001), 1.0, max(uGridExtent, 0.001));
    vNormalizedPosition = aPosition.xz;
    vWorldPosition = aPosition * worldScale + vec3(0.0, -0.035, 0.0);

    // The inverse scale is the normal matrix for this axis-aligned plinth.
    vNormal = normalize(aNormal / worldScale);

    gl_Position =
        uProjection *
        uView *
        vec4(vWorldPosition, 1.0);
}
)glsl";

        constexpr const char *gridFragmentShader = R"glsl(
#version 330 core
in vec3 vWorldPosition;
in vec2 vNormalizedPosition;
in vec3 vNormal;

uniform float uMatrixSpan;
uniform float uAnimationTime;

layout(location = 0) out vec4 sceneColor;
layout(location = 1) out uint pickColor;
layout(location = 2) out vec4 brightColor;

float gridLine(vec2 coordinate) {
    vec2 derivative = max(fwidth(coordinate), vec2(0.0001));
    vec2 distanceToLine =
        abs(fract(coordinate - 0.5) - 0.5) /
        derivative;
    return 1.0 - min(min(distanceToLine.x, distanceToLine.y), 1.0);
}

float lineMask(float distanceValue, float halfWidth) {
    float antialias =
        max(fwidth(distanceValue) * 1.35, 0.0006);

    return 1.0 -
        smoothstep(
            halfWidth,
            halfWidth + antialias,
            abs(distanceValue)
        );
}

float rectangleOutline(
    vec2 position,
    vec2 halfExtent,
    float halfWidth
) {
    float signedDistance =
        max(
            abs(position.x) - halfExtent.x,
            abs(position.y) - halfExtent.y
        );

    return lineMask(signedDistance, halfWidth);
}

void main() {
    vec3 normal = normalize(vNormal);
    float topFace = smoothstep(0.45, 0.88, normal.y);
    vec2 local = vWorldPosition.xz;
    float edgeDistance = max(
        abs(vNormalizedPosition.x),
        abs(vNormalizedPosition.y)
    );
    float edgeFade =
        1.0 - smoothstep(0.70, 1.01, edgeDistance);

    vec3 deepStructure = vec3(0.0015, 0.0045, 0.0105);
    vec3 bevelStructure = vec3(0.0060, 0.0200, 0.0340);
    vec3 deckColor = vec3(0.0028, 0.0090, 0.0185);
    vec3 etchedCyan = vec3(0.030, 0.180, 0.235);
    vec3 frameCyan = vec3(0.055, 0.330, 0.405);
    vec3 selectedGold = vec3(0.92, 0.34, 0.055);

    vec3 color =
        mix(
            deepStructure,
            bevelStructure,
            clamp(normal.y * 0.35 + 0.30, 0.0, 1.0)
        );

    float emissiveMarking = 0.0;

    if (topFace > 0.01) {
        color = deckColor;

        // Floor Field uses a recessed matrix deck with a double frame,
        // alternating cell bays, center axes, and a quiet scanning trace.
        float matrixHalf =
            max(uMatrixSpan * 0.5, 0.5);

        vec2 matrixCoordinate =
            local + vec2(matrixHalf);

        float insideMatrix =
            1.0 -
            step(
                matrixHalf + 0.02,
                max(abs(local.x), abs(local.y))
            );

        vec2 cellIndex =
            floor(matrixCoordinate);

        float checker =
            mod(cellIndex.x + cellIndex.y, 2.0);

        color +=
            mix(
                vec3(0.0015, 0.0060, 0.0120),
                vec3(0.0045, 0.0150, 0.0250),
                checker
            ) *
            insideMatrix;

        float cells =
            gridLine(matrixCoordinate) *
            insideMatrix;

        float innerFrame =
            rectangleOutline(
                local,
                vec2(matrixHalf + 0.06),
                0.018
            );

        float outerFrame =
            rectangleOutline(
                local,
                vec2(matrixHalf + 0.32),
                0.026
            );

        float centerAxes =
            max(
                lineMask(local.x, 0.010),
                lineMask(local.y, 0.010)
            ) *
            insideMatrix;

        float cornerReach =
            matrixHalf + 0.54;

        float cornerBrackets =
            max(
                lineMask(abs(local.x) - cornerReach, 0.028) *
                    step(matrixHalf - 0.72, abs(local.y)),
                lineMask(abs(local.y) - cornerReach, 0.028) *
                    step(matrixHalf - 0.72, abs(local.x))
            );

        float scanPosition =
            mix(
                -matrixHalf,
                matrixHalf,
                fract(uAnimationTime * 0.075)
            );

        float scan =
            lineMask(local.y - scanPosition, 0.018) *
            insideMatrix;

        color += etchedCyan * cells * 0.30;
        color += etchedCyan * centerAxes * 0.34;
        color += frameCyan * innerFrame * 0.92;
        color += frameCyan * outerFrame * 0.48;
        color += frameCyan * cornerBrackets * 0.86;
        color += selectedGold * scan * 0.22;
        emissiveMarking =
            max(
                innerFrame * 0.10 +
                    outerFrame * 0.04,
                scan * 0.13
            );

        color *= mix(0.76, 1.0, edgeFade);
    }

    sceneColor = vec4(color, 1.0);
    pickColor = 0U;
    brightColor = vec4(
        color * emissiveMarking,
        1.0
    );
}
)glsl";

        voxelShaderProgram_ =
                createProgram(
                    voxelVertexShader,
                    voxelFragmentShader,
                    "Density Volume instanced voxel shader"
                );

        ghostShaderProgram_ =
                createProgram(
                    ghostVertexShader,
                    ghostFragmentShader,
                    "Density Volume edge-ghost shader"
                );

        gridShaderProgram_ =
                createProgram(
                    gridVertexShader,
                    gridFragmentShader,
                    "Density Volume ground-grid shader"
                );

        voxelViewUniform_ =
                glGetUniformLocation(
                    voxelShaderProgram_,
                    "uView"
                );

        voxelProjectionUniform_ =
                glGetUniformLocation(
                    voxelShaderProgram_,
                    "uProjection"
                );

        voxelSelectedLayerUniform_ =
                glGetUniformLocation(
                    voxelShaderProgram_,
                    "uSelectedLayer"
                );

        voxelHeatUniform_ =
                glGetUniformLocation(
                    voxelShaderProgram_,
                    "uHeat"
                );

        voxelTopRoundedColumnsUniform_ =
                glGetUniformLocation(
                    voxelShaderProgram_,
                    "uTopRoundedColumns"
                );

        ghostViewUniform_ =
                glGetUniformLocation(
                    ghostShaderProgram_,
                    "uView"
                );

        ghostProjectionUniform_ =
                glGetUniformLocation(
                    ghostShaderProgram_,
                    "uProjection"
                );

        ghostSelectedLayerUniform_ =
                glGetUniformLocation(
                    ghostShaderProgram_,
                    "uSelectedLayer"
                );

        ghostAccentPassUniform_ = glGetUniformLocation(ghostShaderProgram_, "uAccentPass");
        requireUniform(ghostAccentPassUniform_, "ghost uAccentPass");
        ghostFloorFieldUniform_ = glGetUniformLocation(ghostShaderProgram_, "uFloorField");
        requireUniform(ghostFloorFieldUniform_, "ghost uFloorField");

        gridViewUniform_ =
                glGetUniformLocation(
                    gridShaderProgram_,
                    "uView"
                );

        gridProjectionUniform_ =
                glGetUniformLocation(
                    gridShaderProgram_,
                    "uProjection"
                );

        gridExtentUniform_ =
                glGetUniformLocation(
                    gridShaderProgram_,
                    "uGridExtent"
                );

        gridAnimationTimeUniform_ = glGetUniformLocation(gridShaderProgram_, "uAnimationTime");
        gridMatrixSpanUniform_ =
                glGetUniformLocation(
                    gridShaderProgram_,
                    "uMatrixSpan"
                );

        requireUniform(voxelViewUniform_, "uView");
        requireUniform(voxelProjectionUniform_, "uProjection");
        requireUniform(
            voxelSelectedLayerUniform_,
            "uSelectedLayer"
        );
        requireUniform(voxelHeatUniform_, "uHeat");
        requireUniform(
            voxelTopRoundedColumnsUniform_,
            "uTopRoundedColumns"
        );
        requireUniform(ghostViewUniform_, "ghost uView");
        requireUniform(
            ghostProjectionUniform_,
            "ghost uProjection"
        );
        requireUniform(
            ghostSelectedLayerUniform_,
            "ghost uSelectedLayer"
        );
        requireUniform(gridViewUniform_, "uView");
        requireUniform(gridProjectionUniform_, "uProjection");
        requireUniform(gridAnimationTimeUniform_, "uAnimationTime");
        requireUniform(gridExtentUniform_, "uGridExtent");
        requireUniform(
            gridMatrixSpanUniform_,
            "uMatrixSpan"
        );
    }

    void Renderer::createPostProcessPrograms() {
        constexpr const char *fullScreenVertexShader = R"glsl(
#version 330 core
out vec2 vUv;

void main() {
    const vec2 positions[3] = vec2[](
        vec2(-1.0, -1.0),
        vec2( 3.0, -1.0),
        vec2(-1.0,  3.0)
    );
    const vec2 coordinates[3] = vec2[](
        vec2(0.0, 0.0),
        vec2(2.0, 0.0),
        vec2(0.0, 2.0)
    );

    gl_Position = vec4(positions[gl_VertexID], 0.0, 1.0);
    vUv = coordinates[gl_VertexID];
}
)glsl";

        constexpr const char *blurFragmentShader = R"glsl(
#version 330 core
in vec2 vUv;
uniform sampler2D uInput;
uniform bool uHorizontal;
uniform float uRadius;
out vec4 fragmentColor;

void main() {
    const float weights[6] = float[](
        0.2096,
        0.1873,
        0.1328,
        0.0753,
        0.0341,
        0.0123
    );

    vec2 texel = uRadius / vec2(textureSize(uInput, 0));
    vec3 result = texture(uInput, vUv).rgb * weights[0];

    for (int index = 1; index < 6; ++index) {
        vec2 offset = uHorizontal
            ? vec2(texel.x * float(index), 0.0)
            : vec2(0.0, texel.y * float(index));

        result += texture(uInput, vUv + offset).rgb * weights[index];
        result += texture(uInput, vUv - offset).rgb * weights[index];
    }

    fragmentColor = vec4(result, 1.0);
}
)glsl";

        constexpr const char *compositeFragmentShader = R"glsl(
#version 330 core
in vec2 vUv;
uniform sampler2D uScene;
uniform sampler2D uBloom;
out vec4 fragmentColor;

vec3 linearToSrgb(vec3 linearColor) {
    vec3 low =
        linearColor * 12.92;

    vec3 high =
        1.055 *
        pow(max(linearColor, vec3(0.0)), vec3(1.0 / 2.4)) -
        0.055;

    return mix(
        high,
        low,
        lessThanEqual(linearColor, vec3(0.0031308))
    );
}

void main() {
    vec3 scene = texture(uScene, vUv).rgb;
    vec3 bloom = texture(uBloom, vUv).rgb;
    vec3 linearColor =
        scene +
        bloom * 0.40;

    vec2 centered = vUv * 2.0 - 1.0;
    float vignette =
        1.0 -
        smoothstep(0.58, 1.52, dot(centered, centered));

    linearColor *=
        mix(0.90, 1.0, vignette);

    fragmentColor = vec4(
        linearToSrgb(linearColor),
        1.0
    );
}
)glsl";

        blurShaderProgram_ =
                createProgram(
                    fullScreenVertexShader,
                    blurFragmentShader,
                    "Density Volume bloom blur shader"
                );

        compositeShaderProgram_ =
                createProgram(
                    fullScreenVertexShader,
                    compositeFragmentShader,
                    "Density Volume HDR composite shader"
                );

        blurInputUniform_ =
                glGetUniformLocation(
                    blurShaderProgram_,
                    "uInput"
                );

        blurHorizontalUniform_ =
                glGetUniformLocation(
                    blurShaderProgram_,
                    "uHorizontal"
                );

        compositeSceneUniform_ =
                glGetUniformLocation(
                    compositeShaderProgram_,
                    "uScene"
                );

        compositeBloomUniform_ =
                glGetUniformLocation(
                    compositeShaderProgram_,
                    "uBloom"
                );

        blurRadiusUniform_ = glGetUniformLocation(blurShaderProgram_, "uRadius");
        requireUniform(blurRadiusUniform_, "uRadius");
        requireUniform(blurInputUniform_, "uInput");
        requireUniform(blurHorizontalUniform_, "uHorizontal");
        requireUniform(compositeSceneUniform_, "uScene");
        requireUniform(compositeBloomUniform_, "uBloom");
    }

    void Renderer::createVoxelBuffers() {
        static_assert(
            std::is_standard_layout_v<VoxelInstance>
        );

        const auto checkedIndexCount =
                [](const VoxelGeometry &geometry, const char *label) {
            if (
                geometry.indices.size() >
                static_cast<std::size_t>(
                    std::numeric_limits<int>::max()
                )
            ) {
                throw std::runtime_error{
                    std::string{"Density Volume "} +
                    label +
                    " exceeds OpenGL index limits."
                };
            }

            return static_cast<int>(
                geometry.indices.size()
            );
        };

        cubeIndexCount_ =
                checkedIndexCount(
                    voxelGeometry_,
                    "rounded cube"
                );

        floorColumnIndexCount_ =
                checkedIndexCount(
                    floorColumnGeometry_,
                    "rounded-top column"
                );

        glGenBuffers(1, &instanceBuffer_);

        const auto createGeometryBuffers =
                [this](
                    const VoxelGeometry &geometry,
                    unsigned int &vertexArray,
                    unsigned int &vertexBuffer,
                    unsigned int &indexBuffer
                ) {
            glGenVertexArrays(1, &vertexArray);
            glGenBuffers(1, &vertexBuffer);
            glGenBuffers(1, &indexBuffer);
            glBindVertexArray(vertexArray);

            glBindBuffer(
                GL_ARRAY_BUFFER,
                vertexBuffer
            );

            glBufferData(
                GL_ARRAY_BUFFER,
                static_cast<GLsizeiptr>(
                    geometry.vertices.size() *
                    sizeof(VoxelVertex)
                ),
                geometry.vertices.data(),
                GL_STATIC_DRAW
            );

            glVertexAttribPointer(
                0,
                3,
                GL_FLOAT,
                GL_FALSE,
                static_cast<int>(sizeof(VoxelVertex)),
                reinterpret_cast<const void *>(
                    offsetof(VoxelVertex, position)
                )
            );

            glEnableVertexAttribArray(0);

            glVertexAttribPointer(
                1,
                3,
                GL_FLOAT,
                GL_FALSE,
                static_cast<int>(sizeof(VoxelVertex)),
                reinterpret_cast<const void *>(
                    offsetof(VoxelVertex, normal)
                )
            );

            glEnableVertexAttribArray(1);

            glBindBuffer(
                GL_ELEMENT_ARRAY_BUFFER,
                indexBuffer
            );

            glBufferData(
                GL_ELEMENT_ARRAY_BUFFER,
                static_cast<GLsizeiptr>(
                    geometry.indices.size() *
                    sizeof(std::uint32_t)
                ),
                geometry.indices.data(),
                GL_STATIC_DRAW
            );

            bindInstanceAttributes(instanceBuffer_);
        };

        createGeometryBuffers(
            voxelGeometry_,
            voxelVertexArray_,
            voxelVertexBuffer_,
            voxelIndexBuffer_
        );

        createGeometryBuffers(
            floorColumnGeometry_,
            floorColumnVertexArray_,
            floorColumnVertexBuffer_,
            floorColumnIndexBuffer_
        );

        glBindVertexArray(0);
    }

    void Renderer::createGhostBuffers() {
        constexpr std::array<float, 24U> vertices{
            -0.5F, -0.5F, -0.5F,
             0.5F, -0.5F, -0.5F,
             0.5F, -0.5F,  0.5F,
            -0.5F, -0.5F,  0.5F,
            -0.5F,  0.5F, -0.5F,
             0.5F,  0.5F, -0.5F,
             0.5F,  0.5F,  0.5F,
            -0.5F,  0.5F,  0.5F
        };

        constexpr std::array<std::uint32_t, 60U> indices{
            0U, 1U,
            1U, 2U,
            2U, 3U,
            3U, 0U,
            4U, 5U,
            5U, 6U,
            6U, 7U,
            7U, 4U,
            0U, 4U,
            1U, 5U,
            2U, 6U,
            3U, 7U,
            // Six filled faces for the active gate overlay.
            0, 1, 2, 0, 2, 3,
            4, 5, 6, 4, 6, 7,
            0, 1, 5, 0, 5, 4,
            1, 2, 6, 1, 6, 5,
            2, 3, 7, 2, 7, 6,
            3, 0, 4, 3, 4, 7
        };

        glGenVertexArrays(1, &ghostVertexArray_);
        glGenBuffers(1, &ghostVertexBuffer_);
        glGenBuffers(1, &ghostIndexBuffer_);
        glGenBuffers(1, &ghostInstanceBuffer_);
        glBindVertexArray(ghostVertexArray_);

        glBindBuffer(
            GL_ARRAY_BUFFER,
            ghostVertexBuffer_
        );

        glBufferData(
            GL_ARRAY_BUFFER,
            static_cast<GLsizeiptr>(
                vertices.size() * sizeof(float)
            ),
            vertices.data(),
            GL_STATIC_DRAW
        );

        glVertexAttribPointer(
            0,
            3,
            GL_FLOAT,
            GL_FALSE,
            3 * static_cast<int>(sizeof(float)),
            nullptr
        );

        glEnableVertexAttribArray(0);

        glBindBuffer(
            GL_ELEMENT_ARRAY_BUFFER,
            ghostIndexBuffer_
        );

        glBufferData(
            GL_ELEMENT_ARRAY_BUFFER,
            static_cast<GLsizeiptr>(
                indices.size() *
                sizeof(std::uint32_t)
            ),
            indices.data(),
            GL_STATIC_DRAW
        );

        bindInstanceAttributes(ghostInstanceBuffer_);
        glBindVertexArray(0);
    }

    void Renderer::createGridBuffers() {
        static_assert(
            std::is_standard_layout_v<
                ReferenceSurfaceVertex
            >
        );

        // Clipped corners and real side faces keep the base readable from low
        // camera angles. Procedural markings are applied only to the top deck.
        constexpr std::array<
            std::array<float, 2U>,
            8U
        > ring{
            std::array{-0.88F, -1.00F},
            std::array{ 0.88F, -1.00F},
            std::array{ 1.00F, -0.88F},
            std::array{ 1.00F,  0.88F},
            std::array{ 0.88F,  1.00F},
            std::array{-0.88F,  1.00F},
            std::array{-1.00F,  0.88F},
            std::array{-1.00F, -0.88F}
        };

        constexpr float innerScale =
                0.985F;

        constexpr float bevelDepth =
                -0.055F;

        constexpr float sideDepth =
                -0.18F;

        std::vector<ReferenceSurfaceVertex> vertices;
        std::vector<std::uint32_t> indices;
        vertices.reserve(73U);
        indices.reserve(120U);

        const auto appendVertex =
                [&vertices](
                    const float x,
                    const float y,
                    const float z,
                    const float normalX,
                    const float normalY,
                    const float normalZ
                ) {
                    vertices.push_back(
                        ReferenceSurfaceVertex{
                            .position{x, y, z},
                            .normal{
                                normalX,
                                normalY,
                                normalZ
                            }
                        }
                    );

                    return static_cast<std::uint32_t>(
                        vertices.size() - 1U
                    );
                };

        const std::uint32_t topCenter =
                appendVertex(
                    0.0F,
                    0.0F,
                    0.0F,
                    0.0F,
                    1.0F,
                    0.0F
                );

        std::array<std::uint32_t, ring.size()> topRing{};

        for (std::size_t index = 0U; index < ring.size(); ++index) {
            topRing[index] =
                    appendVertex(
                        ring[index][0] * innerScale,
                        0.0F,
                        ring[index][1] * innerScale,
                        0.0F,
                        1.0F,
                        0.0F
                    );
        }

        for (std::size_t index = 0U; index < ring.size(); ++index) {
            const std::size_t next =
                    (index + 1U) % ring.size();

            indices.push_back(topCenter);
            indices.push_back(topRing[next]);
            indices.push_back(topRing[index]);
        }

        for (std::size_t index = 0U; index < ring.size(); ++index) {
            const std::size_t next =
                    (index + 1U) % ring.size();

            const float edgeX =
                    ring[next][0] - ring[index][0];

            const float edgeZ =
                    ring[next][1] - ring[index][1];

            const float edgeLength =
                    std::max(
                        std::hypot(edgeX, edgeZ),
                        0.001F
                    );

            const float outwardX =
                    edgeZ / edgeLength;

            const float outwardZ =
                    -edgeX / edgeLength;

            constexpr float bevelUp =
                    0.72F;

            constexpr float bevelOut =
                    0.69F;

            const std::uint32_t first =
                    appendVertex(
                        ring[index][0] * innerScale,
                        0.0F,
                        ring[index][1] * innerScale,
                        outwardX * bevelOut,
                        bevelUp,
                        outwardZ * bevelOut
                    );

            appendVertex(
                ring[next][0] * innerScale,
                0.0F,
                ring[next][1] * innerScale,
                outwardX * bevelOut,
                bevelUp,
                outwardZ * bevelOut
            );

            appendVertex(
                ring[next][0],
                bevelDepth,
                ring[next][1],
                outwardX * bevelOut,
                bevelUp,
                outwardZ * bevelOut
            );

            appendVertex(
                ring[index][0],
                bevelDepth,
                ring[index][1],
                outwardX * bevelOut,
                bevelUp,
                outwardZ * bevelOut
            );

            indices.insert(
                indices.end(),
                {
                    first,
                    first + 2U,
                    first + 1U,
                    first,
                    first + 3U,
                    first + 2U
                }
            );

            const std::uint32_t sideFirst =
                    appendVertex(
                        ring[index][0],
                        bevelDepth,
                        ring[index][1],
                        outwardX,
                        0.0F,
                        outwardZ
                    );

            appendVertex(
                ring[next][0],
                bevelDepth,
                ring[next][1],
                outwardX,
                0.0F,
                outwardZ
            );

            appendVertex(
                ring[next][0],
                sideDepth,
                ring[next][1],
                outwardX,
                0.0F,
                outwardZ
            );

            appendVertex(
                ring[index][0],
                sideDepth,
                ring[index][1],
                outwardX,
                0.0F,
                outwardZ
            );

            indices.insert(
                indices.end(),
                {
                    sideFirst,
                    sideFirst + 2U,
                    sideFirst + 1U,
                    sideFirst,
                    sideFirst + 3U,
                    sideFirst + 2U
                }
            );
        }

        if (
            indices.size() >
            static_cast<std::size_t>(
                std::numeric_limits<int>::max()
            )
        ) {
            throw std::runtime_error{
                "Density Volume reference surface exceeds OpenGL index limits."
            };
        }

        gridIndexCount_ =
                static_cast<int>(
                    indices.size()
                );

        glGenVertexArrays(1, &gridVertexArray_);
        glGenBuffers(1, &gridVertexBuffer_);
        glGenBuffers(1, &gridIndexBuffer_);
        glBindVertexArray(gridVertexArray_);

        glBindBuffer(
            GL_ARRAY_BUFFER,
            gridVertexBuffer_
        );

        glBufferData(
            GL_ARRAY_BUFFER,
            static_cast<GLsizeiptr>(
                vertices.size() *
                sizeof(ReferenceSurfaceVertex)
            ),
            vertices.data(),
            GL_STATIC_DRAW
        );

        glVertexAttribPointer(
            0,
            3,
            GL_FLOAT,
            GL_FALSE,
            static_cast<int>(
                sizeof(ReferenceSurfaceVertex)
            ),
            reinterpret_cast<const void *>(
                offsetof(
                    ReferenceSurfaceVertex,
                    position
                )
            )
        );

        glEnableVertexAttribArray(0);

        glVertexAttribPointer(
            1,
            3,
            GL_FLOAT,
            GL_FALSE,
            static_cast<int>(
                sizeof(ReferenceSurfaceVertex)
            ),
            reinterpret_cast<const void *>(
                offsetof(
                    ReferenceSurfaceVertex,
                    normal
                )
            )
        );

        glEnableVertexAttribArray(1);

        glBindBuffer(
            GL_ELEMENT_ARRAY_BUFFER,
            gridIndexBuffer_
        );

        glBufferData(
            GL_ELEMENT_ARRAY_BUFFER,
            static_cast<GLsizeiptr>(
                indices.size() *
                sizeof(std::uint32_t)
            ),
            indices.data(),
            GL_STATIC_DRAW
        );

        glBindVertexArray(0);
    }

    void Renderer::createPostProcessVertexArray() {
        glGenVertexArrays(1, &postProcessVertexArray_);
    }

    void Renderer::uploadInstances() {
        if (
            scene_.voxels.size() >
                static_cast<std::size_t>(
                    std::numeric_limits<int>::max()
                ) ||
            scene_.ghostVoxels.size() >
            static_cast<std::size_t>(
                std::numeric_limits<int>::max()
            )
        ) {
            throw std::runtime_error{
                "Density Volume instance count exceeds OpenGL limits."
            };
        }

        const auto upload =
                [](
                    const unsigned int buffer,
                    const std::vector<VoxelInstance> &instances,
                    std::size_t &capacity
                ) {
                    glBindBuffer(
                        GL_ARRAY_BUFFER,
                        buffer
                    );

                    if (instances.size() > capacity) {
                        const std::size_t grownCapacity =
                                std::max(
                                    instances.size(),
                                    capacity +
                                    capacity / 2U +
                                    256U
                                );

                        glBufferData(
                            GL_ARRAY_BUFFER,
                            static_cast<GLsizeiptr>(
                                grownCapacity *
                                sizeof(VoxelInstance)
                            ),
                            nullptr,
                            GL_DYNAMIC_DRAW
                        );

                        capacity =
                                grownCapacity;
                    }

                    if (!instances.empty()) {
                        glBufferSubData(
                            GL_ARRAY_BUFFER,
                            0,
                            static_cast<GLsizeiptr>(
                                instances.size() *
                                sizeof(VoxelInstance)
                            ),
                            instances.data()
                        );
                    }
                };

        upload(
            instanceBuffer_,
            scene_.voxels,
            instanceCapacity_
        );

        upload(
            ghostInstanceBuffer_,
            scene_.ghostVoxels,
            ghostInstanceCapacity_
        );
    }

    void Renderer::resizeFramebuffer(
        const int width,
        const int height
    ) {
        int previousFramebuffer{};
        int previousTexture{};
        int previousRenderbuffer{};

        glGetIntegerv(
            GL_FRAMEBUFFER_BINDING,
            &previousFramebuffer
        );

        glGetIntegerv(
            GL_TEXTURE_BINDING_2D,
            &previousTexture
        );

        glGetIntegerv(
            GL_RENDERBUFFER_BINDING,
            &previousRenderbuffer
        );

        const int bloomWidth =
                std::max(width / 2, 1);

        const int bloomHeight =
                std::max(height / 2, 1);

        const auto allocateColorTexture =
                [](
                    const unsigned int texture,
                    const int internalFormat,
                    const unsigned int dataType,
                    const int textureWidth,
                    const int textureHeight
                ) {
                    glBindTexture(GL_TEXTURE_2D, texture);
                    glTexImage2D(
                        GL_TEXTURE_2D,
                        0,
                        internalFormat,
                        textureWidth,
                        textureHeight,
                        0,
                        GL_RGBA,
                        dataType,
                        nullptr
                    );

                    glTexParameteri(
                        GL_TEXTURE_2D,
                        GL_TEXTURE_MIN_FILTER,
                        GL_LINEAR
                    );

                    glTexParameteri(
                        GL_TEXTURE_2D,
                        GL_TEXTURE_MAG_FILTER,
                        GL_LINEAR
                    );

                    glTexParameteri(
                        GL_TEXTURE_2D,
                        GL_TEXTURE_WRAP_S,
                        GL_CLAMP_TO_EDGE
                    );

                    glTexParameteri(
                        GL_TEXTURE_2D,
                        GL_TEXTURE_WRAP_T,
                        GL_CLAMP_TO_EDGE
                    );
                };

        allocateColorTexture(
            sceneColorTexture_,
            GL_RGBA16F,
            GL_FLOAT,
            width,
            height
        );

        allocateColorTexture(
            brightTexture_,
            GL_RGBA16F,
            GL_FLOAT,
            width,
            height
        );

        allocateColorTexture(
            blurTextures_[0],
            GL_RGBA16F,
            GL_FLOAT,
            bloomWidth,
            bloomHeight
        );

        allocateColorTexture(
            blurTextures_[1],
            GL_RGBA16F,
            GL_FLOAT,
            bloomWidth,
            bloomHeight
        );

        allocateColorTexture(
            colorTexture_,
            GL_RGBA8,
            GL_UNSIGNED_BYTE,
            width,
            height
        );

        glBindTexture(
            GL_TEXTURE_2D,
            pickTexture_
        );

        glTexImage2D(
            GL_TEXTURE_2D,
            0,
            GL_R32UI,
            width,
            height,
            0,
            GL_RED_INTEGER,
            GL_UNSIGNED_INT,
            nullptr
        );

        glTexParameteri(
            GL_TEXTURE_2D,
            GL_TEXTURE_MIN_FILTER,
            GL_NEAREST
        );

        glTexParameteri(
            GL_TEXTURE_2D,
            GL_TEXTURE_MAG_FILTER,
            GL_NEAREST
        );

        glTexParameteri(
            GL_TEXTURE_2D,
            GL_TEXTURE_WRAP_S,
            GL_CLAMP_TO_EDGE
        );

        glTexParameteri(
            GL_TEXTURE_2D,
            GL_TEXTURE_WRAP_T,
            GL_CLAMP_TO_EDGE
        );

        glBindRenderbuffer(
            GL_RENDERBUFFER,
            depthStencilBuffer_
        );

        glRenderbufferStorage(
            GL_RENDERBUFFER,
            GL_DEPTH24_STENCIL8,
            width,
            height
        );

        glBindFramebuffer(
            GL_FRAMEBUFFER,
            framebuffer_
        );

        glFramebufferTexture2D(
            GL_FRAMEBUFFER,
            GL_COLOR_ATTACHMENT0,
            GL_TEXTURE_2D,
            sceneColorTexture_,
            0
        );

        glFramebufferTexture2D(
            GL_FRAMEBUFFER,
            GL_COLOR_ATTACHMENT1,
            GL_TEXTURE_2D,
            pickTexture_,
            0
        );

        glFramebufferTexture2D(
            GL_FRAMEBUFFER,
            GL_COLOR_ATTACHMENT2,
            GL_TEXTURE_2D,
            brightTexture_,
            0
        );

        glFramebufferRenderbuffer(
            GL_FRAMEBUFFER,
            GL_DEPTH_STENCIL_ATTACHMENT,
            GL_RENDERBUFFER,
            depthStencilBuffer_
        );

        constexpr std::array<unsigned int, 3U> drawBuffers{
            GL_COLOR_ATTACHMENT0,
            GL_COLOR_ATTACHMENT1,
            GL_COLOR_ATTACHMENT2
        };

        glDrawBuffers(
            static_cast<int>(drawBuffers.size()),
            drawBuffers.data()
        );

        bool complete =
                glCheckFramebufferStatus(GL_FRAMEBUFFER) ==
                GL_FRAMEBUFFER_COMPLETE;

        for (std::size_t index = 0U; index < 2U; ++index) {
            glBindFramebuffer(
                GL_FRAMEBUFFER,
                blurFramebuffers_[index]
            );

            glFramebufferTexture2D(
                GL_FRAMEBUFFER,
                GL_COLOR_ATTACHMENT0,
                GL_TEXTURE_2D,
                blurTextures_[index],
                0
            );

            glDrawBuffer(GL_COLOR_ATTACHMENT0);

            complete =
                    complete &&
                    glCheckFramebufferStatus(GL_FRAMEBUFFER) ==
                    GL_FRAMEBUFFER_COMPLETE;
        }

        glBindFramebuffer(
            GL_FRAMEBUFFER,
            compositeFramebuffer_
        );

        glFramebufferTexture2D(
            GL_FRAMEBUFFER,
            GL_COLOR_ATTACHMENT0,
            GL_TEXTURE_2D,
            colorTexture_,
            0
        );

        glDrawBuffer(GL_COLOR_ATTACHMENT0);

        complete =
                complete &&
                glCheckFramebufferStatus(GL_FRAMEBUFFER) ==
                GL_FRAMEBUFFER_COMPLETE;

        glBindFramebuffer(
            GL_FRAMEBUFFER,
            static_cast<unsigned int>(previousFramebuffer)
        );

        glBindRenderbuffer(
            GL_RENDERBUFFER,
            static_cast<unsigned int>(previousRenderbuffer)
        );

        glBindTexture(
            GL_TEXTURE_2D,
            static_cast<unsigned int>(previousTexture)
        );

        if (!complete) {
            throw std::runtime_error{
                "Density Volume scene framebuffer is incomplete."
            };
        }

        framebufferWidth_ = width;
        framebufferHeight_ = height;
    }

    void Renderer::renderPostProcess(
        const int width,
        const int height
    ) {
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_CULL_FACE);
        glDisable(GL_BLEND);
        glBindVertexArray(postProcessVertexArray_);
        glUseProgram(blurShaderProgram_);
        glUniform1i(blurInputUniform_, 0);
        const bool stack = sceneMode_ == VisualizationMode::LayerStack;
        const int blurPassCount = stack ? 8 : 4;

        const int bloomWidth =
                std::max(width / 2, 1);

        const int bloomHeight =
                std::max(height / 2, 1);

        for (int pass = 0; pass < blurPassCount; ++pass) {
            // Blur adjacent texels before widening the kernel to avoid visible bands.
            const float radius = stack ? static_cast<float>(1 << (pass / 2)) : 1.0F;
            glUniform1f(blurRadiusUniform_, radius);
            const std::size_t outputIndex =
                    static_cast<std::size_t>(pass % 2);

            const unsigned int inputTexture =
                    pass == 0
                        ? brightTexture_
                        : blurTextures_[1U - outputIndex];

            glBindFramebuffer(
                GL_FRAMEBUFFER,
                blurFramebuffers_[outputIndex]
            );

            glViewport(
                0,
                0,
                bloomWidth,
                bloomHeight
            );
            glUniform1i(
                blurHorizontalUniform_,
                pass % 2 == 0 ? 1 : 0
            );

            glActiveTexture(GL_TEXTURE0);
            glBindTexture(
                GL_TEXTURE_2D,
                inputTexture
            );

            glDrawArrays(GL_TRIANGLES, 0, 3);
        }

        const unsigned int blurredTexture =
                blurTextures_[
                    static_cast<std::size_t>(
                        (blurPassCount - 1) % 2
                    )
                ];

        glBindFramebuffer(
            GL_FRAMEBUFFER,
            compositeFramebuffer_
        );

        glViewport(0, 0, width, height);
        glUseProgram(compositeShaderProgram_);
        glUniform1i(compositeSceneUniform_, 0);
        glUniform1i(compositeBloomUniform_, 1);

        glActiveTexture(GL_TEXTURE0);
        glBindTexture(
            GL_TEXTURE_2D,
            sceneColorTexture_
        );

        glActiveTexture(GL_TEXTURE1);
        glBindTexture(
            GL_TEXTURE_2D,
            blurredTexture
        );

        glDrawArrays(GL_TRIANGLES, 0, 3);
        glActiveTexture(GL_TEXTURE0);
    }
}
