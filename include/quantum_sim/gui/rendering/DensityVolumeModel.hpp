#pragma once

#include "quantum_sim/debug/DebuggerSession.hpp"
#include "quantum_sim/util/StopToken.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace quantum_sim::gui::density_volume {
    /**
     * One row/column bucket used when a register is larger than the render grid.
     */
    struct DensityBin {
        std::size_t firstState{};
        std::size_t lastState{};
        std::size_t strongestState{};
        double probability{};
        double aggregateReal{};
        double aggregateImaginary{};
        double strongestPhase{};
        std::string label;
    };

    /**
     * Numerically derived value for one density-matrix cell.
     */
    struct DensityCell {
        std::size_t row{};
        std::size_t column{};
        double magnitude{};
        double intensity{};
        double phaseRadians{};
        double real{};
        double imaginary{};
        // Signed overlay strength. Cyan marks single-qubit pairs, amber marks multi-qubit pairs.
        float gateAccent{};
    };

    /**
     * Density matrix produced by one state in the debugger history.
     */
    struct DensityLayer {
        std::size_t index{};
        std::size_t dimension{};
        std::size_t sourceStateCount{};
        bool bucketed{};
        std::string label;
        std::vector<DensityBin> bins;
        std::vector<DensityCell> cells;

        /**
         * Returns a matrix cell using row-major display indexing.
         *
         * Display axes use bit-reversed basis ordering so q0 changes along
         * adjacent cells without changing the simulator's numerical convention.
         *
         * @throws std::out_of_range when row or column is outside dimension.
         */
        [[nodiscard]] const DensityCell &cellAt(
            std::size_t row,
            std::size_t column
        ) const;

        /**
         * Finds the strongest cell used for relative layer geometry.
         *
         * @return Largest finite non-negative magnitude in this layer.
         */
        [[nodiscard]] double maximumCellMagnitude() const noexcept;
    };

    /**
     * Initial-state matrix plus every post-instruction density matrix.
     */
    struct DensityStack {
        std::vector<DensityLayer> layers;
        double maximumMagnitude{};
        std::uint64_t fingerprint{};
    };

    /**
     * Converts debugger states into exact or explicitly bucketed density data.
     *
     * Rows and columns are arranged in bit-reversed display order for both the
     * 2D heatmap and 3D volume. State amplitudes and circuit execution remain
     * in the simulator's q0-most-significant convention.
     */
    class DensityModel {
    public:
        /**
         * Builds the complete debugger density history.
         *
         * Registers with at most maximumDimension states keep every exact
         * density-matrix cell. Larger registers are grouped into probability
         * preserving row/column buckets. Both forms receive the same
         * bit-reversed visual axis ordering.
         *
         * @param session Debugger trace whose initial and post-step states are converted.
         * @param maximumDimension Largest square matrix dimension to generate.
         * @return Shared numerical model for both 3D and 2D Density Volume views.
         */
        [[nodiscard]] static DensityStack build(
            const debug::DebuggerSession &session,
            std::size_t maximumDimension = 16U,
            util::StopToken stopToken = {}
        );

        /**
         * Preserves unaffected density layers and rebuilds only an edited suffix.
         *
         * @param stack Existing stack whose layers before the edited instruction remain valid.
         * @param session Updated debugger trace.
         * @param firstChangedInstruction Earliest edited instruction index.
         * @param maximumDimension Largest square matrix dimension to generate.
         */
        static void rebuildFrom(
            DensityStack &stack,
            const debug::DebuggerSession &session,
            std::size_t firstChangedInstruction,
            std::size_t maximumDimension = 16U,
            util::StopToken stopToken = {}
        );

        /**
         * Derives a non-destructive complex difference between two layers.
         *
         * @param selected Layer treated as the current state.
         * @param reference Earlier or comparison layer to subtract.
         * @return Display layer containing selected - reference per cell.
         * @throws std::invalid_argument when matrix dimensions differ.
         */
        [[nodiscard]] static DensityLayer difference(
            const DensityLayer &selected,
            const DensityLayer &reference
        );
    };
}
