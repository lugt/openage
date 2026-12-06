// Copyright 2015-2024 the openage authors. See copying.md for legal info.

#include "log/log.h"
#include "testing/testing.h"

#include "coord/tile.h"
#include "pathfinding/cost_field.h"
#include "pathfinding/definitions.h"
#include "pathfinding/flow_field.h"
#include "pathfinding/grid.h"
#include "pathfinding/integration_field.h"
#include "pathfinding/integrator.h"
#include "pathfinding/sector.h"
#include "pathfinding/types.h"
#include "time/time.h"


namespace openage {
namespace path {
namespace tests {

void flow_field() {
	// Create initial cost grid
	auto cost_field = std::make_shared<CostField>(3);

	// | 1 | 1 | 1 |
	// | 1 | X | 1 |
	// | 1 | 1 | 1 |
	const time::time_t time = time::TIME_ZERO;
	cost_field->set_costs({1, 1, 1, 1, 255, 1, 1, 1, 1}, time);

	// Test the different field types
	{
		auto integration_field = std::make_shared<IntegrationField>(3);
		integration_field->integrate_cost(cost_field, coord::tile_delta{2, 2});
		auto &int_cells = integration_field->get_cells();

		// The integration field should look like:
		// | 4 | 3 | 2 |
		// | 3 | X | 1 |
		// | 2 | 1 | 0 |
		auto int_expected = std::vector<integrated_cost_t>{
			4,
			3,
			2,
			3,
			65535,
			1,
			2,
			1,
			0,
		};

		// The flow field for targeting (2, 2) hould look like this:
		// | E  | SE | S |
		// | SE | X  | S |
		// | E  | E  | N |
		auto ff_expected = std::vector<flow_t>{
			FLOW_PATHABLE_MASK | static_cast<uint8_t>(flow_dir_t::EAST),
			FLOW_PATHABLE_MASK | static_cast<uint8_t>(flow_dir_t::SOUTH_EAST),
			FLOW_PATHABLE_MASK | static_cast<uint8_t>(flow_dir_t::SOUTH),
			FLOW_PATHABLE_MASK | static_cast<uint8_t>(flow_dir_t::SOUTH_EAST),
			0,
			FLOW_PATHABLE_MASK | static_cast<uint8_t>(flow_dir_t::SOUTH),
			FLOW_PATHABLE_MASK | static_cast<uint8_t>(flow_dir_t::EAST),
			FLOW_PATHABLE_MASK | static_cast<uint8_t>(flow_dir_t::EAST),
			FLOW_TARGET_MASK | FLOW_PATHABLE_MASK | static_cast<uint8_t>(flow_dir_t::NORTH),
		};

		// Compare the integration field cells with the expected values
		for (size_t i = 0; i < int_cells.size(); i++) {
			TESTEQUALS(int_cells[i].cost, int_expected[i]);
		}

		// Build the flow field
		auto flow_field = std::make_shared<FlowField>(3);
		flow_field->build(integration_field);
		auto ff_cells = flow_field->get_cells();

		// Compare the flow field cells with the expected values
		for (size_t i = 0; i < ff_cells.size(); i++) {
			TESTEQUALS(ff_cells[i], ff_expected[i]);
		}
	}

	// Integrator test
	{
		// Integrator for managing the flow field
		auto integrator = std::make_shared<Integrator>();

		// Build the flow field
		auto flow_field = integrator->get(cost_field, coord::tile_delta{2, 2}).second;
		auto &ff_cells = flow_field->get_cells();

		// The flow field for targeting (2, 2) hould look like this:
		// | E  | SE | S |
		// | SE | X  | S |
		// | E  | E  | N |
		auto ff_expected = std::vector<flow_t>{
			FLOW_PATHABLE_MASK | static_cast<uint8_t>(flow_dir_t::EAST),
			FLOW_PATHABLE_MASK | static_cast<uint8_t>(flow_dir_t::SOUTH_EAST),
			FLOW_LOS_MASK | FLOW_PATHABLE_MASK | static_cast<uint8_t>(flow_dir_t::SOUTH),
			FLOW_PATHABLE_MASK | static_cast<uint8_t>(flow_dir_t::SOUTH_EAST),
			0,
			FLOW_LOS_MASK | FLOW_PATHABLE_MASK | static_cast<uint8_t>(flow_dir_t::SOUTH),
			FLOW_LOS_MASK | FLOW_PATHABLE_MASK | static_cast<uint8_t>(flow_dir_t::EAST),
			FLOW_LOS_MASK | FLOW_PATHABLE_MASK | static_cast<uint8_t>(flow_dir_t::EAST),
			FLOW_LOS_MASK | FLOW_PATHABLE_MASK | FLOW_TARGET_MASK,
		};

		// Compare the flow field cells with the expected values
		for (size_t i = 0; i < ff_cells.size(); i++) {
			TESTEQUALS(ff_cells[i], ff_expected[i]);
		}
	}
}

void grid_from_sectors() {
	std::vector<std::shared_ptr<Sector>> sectors;
	for (size_t y = 0; y < 2; y++) {
		for (size_t x = 0; x < 3; x++) {
			sectors.push_back(std::make_shared<Sector>(sectors.size(), coord::chunk(x, y), 5));
		}
	}

	Grid grid{0, util::Vector2s{3, 2}, std::move(sectors)};
	TESTEQUALS(grid.get_sector_size(), 5);
	TESTEQUALS(grid.get_sectors().size(), 6);
	TESTEQUALS(grid.get_sector(2, 1)->get_id(), 5);
	TESTTHROWS(grid.get_sector(3, 0));
	TESTTHROWS(grid.get_sector(0, 2));
}

void field_bounds() {
	auto costs = std::make_shared<CostField>(2);
	IntegrationField integration{2};
	FlowField flow{2};

	costs->set_cost(1, 1, COST_IMPASSABLE, time::TIME_MAX);
	TESTEQUALS(costs->get_cost(1, 1), COST_IMPASSABLE);
	TESTTHROWS(costs->get_cost(2, 0));
	TESTTHROWS(costs->get_cost(0, 2));
	TESTTHROWS(costs->get_cost(coord::tile_delta{-1, 1}));
	TESTTHROWS(costs->set_cost(2, 0, COST_IMPASSABLE, time::TIME_ZERO));
	TESTTHROWS(costs->set_cost(coord::tile_delta{-1, 1}, COST_IMPASSABLE, time::TIME_ZERO));
	TESTTHROWS(costs->set_cost(4, COST_IMPASSABLE, time::TIME_ZERO));
	TESTEQUALS(costs->get_cost(0, 1), COST_MIN);
	TESTEQUALS(costs->is_dirty(time::TIME_ZERO), false);

	TESTTHROWS(integration.get_cell(2, 0));
	TESTTHROWS(integration.get_cell(0, 2));
	TESTTHROWS(integration.get_cell(coord::tile_delta{-1, 1}));
	TESTTHROWS(integration.integrate_cost(costs, coord::tile_delta{2, 0}));
	TESTTHROWS(integration.integrate_cost(costs, coord::tile_delta{0, 2}));
	TESTTHROWS(integration.integrate_cost(costs, coord::tile_delta{-1, 1}));
	TESTTHROWS(integration.integrate_los(costs, coord::tile_delta{-1, 1}));
	TESTEQUALS(integration.get_cell(0, 1).cost, INTEGRATED_COST_UNREACHABLE);
	integration.integrate_cost(costs, coord::tile_delta{1, 1});
	TESTEQUALS(integration.get_cell(1, 1).cost, INTEGRATED_COST_START);

	TESTEQUALS(flow.get_cell(1, 1), FLOW_INIT);
	TESTTHROWS(flow.get_cell(2, 0));
	TESTTHROWS(flow.get_cell(0, 2));
	TESTTHROWS(flow.get_cell(coord::tile_delta{-1, 1}));
}


} // namespace tests
} // namespace path
} // namespace openage
