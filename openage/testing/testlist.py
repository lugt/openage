# Copyright 2015-2026 the openage authors. See copying.md for legal info.

"""Lists of all possible tests; enter your tests here."""


def doctest_modules():
    """
    Yields the names of all Python modules that shall be tested during doctest.
    """

    yield "openage.convert.entity_object.export.metadata_export"
    yield "openage.util.bytequeue"
    yield "openage.util.math"
    yield "openage.util.strings"
    yield "openage.util.system"
    yield "openage.util.version"


def tests_py():
    """
    Yields tuples of (name, description, condition_function)
    for all Python test methods.

    If no description is required, just the name may be yielded.
    """

    yield ("openage.testing.doctest.test", "doctest on all modules from DOCTEST_MODULES")
    yield "openage.testing.launcher.standard_game_maps"
    yield "openage.testing.launcher.converted_campaign_imports"
    yield "openage.testing.launcher.converted_campaign_selectable_definitions"
    yield "openage.testing.launcher.launch_contracts"
    yield "openage.testing.launcher.dump_save_outside_build"
    yield "openage.testing.launcher.original_aoe2_archive"
    yield "openage.testing.launcher.parallel_golden_contracts"
    yield "openage.testing.terrain.cached_conversion"
    yield "openage.convert.processor.conversion.de2.tests.media_requests"
    yield "openage.testing.terrain.catalog_conversion"
    yield "openage.testing.snapshot.headless_regression"
    yield (
        "openage.testing.parity.tests.comparator_unit",
        "differential parity comparator, observability gaps, and AoE2Control adapter unit tests",
    )
    yield (
        "openage.testing.parity.tests.villager_parity_acceptance",
        "live GameSimulation parity acceptance: build, blocked build, gather wood x2, save/reload, RL env",
        lambda env: env["has_assets"],
    )
    yield (
        "openage.testing.wallace_golden.mission1_golden",
        "tick-driven golden regression suite for William Wallace Mission 1",
        lambda env: env["has_assets"],
    )
    yield (
        "openage.testing.wallace_golden.mission2_golden",
        "tick-driven golden regression suite for William Wallace Mission 2",
        lambda env: env["has_assets"],
    )
    yield (
        "openage.testing.wallace_golden.mission3_golden",
        "tick-driven golden regression suite for William Wallace Mission 3",
        lambda env: env["has_assets"],
    )
    yield (
        "openage.testing.wallace_golden.mission4_golden",
        "tick-driven golden regression suite for William Wallace Mission 4",
        lambda env: env["has_assets"],
    )
    yield (
        "openage.testing.wallace_golden.mission5_golden",
        "tick-driven golden regression suite for William Wallace Mission 5",
        lambda env: env["has_assets"],
    )
    yield (
        "openage.testing.wallace_golden.mission6_golden",
        "tick-driven golden regression suite for William Wallace Mission 6",
        lambda env: env["has_assets"],
    )
    yield (
        "openage.testing.wallace_golden.mission7_golden",
        "tick-driven golden regression suite for William Wallace Mission 7",
        lambda env: env["has_assets"],
    )
    yield (
        "openage.testing.wallace_golden.ai_mission1_golden",
        "computer-player decisions and operation replay on Wallace Mission 1",
        lambda env: env["has_assets"],
    )
    yield (
        "openage.testing.wallace_golden.ai_mission2_golden",
        "economic computer-player operation replay on Wallace Mission 2",
        lambda env: env["has_assets"],
    )
    yield (
        "openage.testing.wallace_golden.ai_barbarossa_golden",
        "two-player AI operation replay on the original Barbarossa map sandbox",
        lambda env: env["has_assets"],
    )
    yield (
        "openage.testing.wallace_golden.movement_golden",
        "Mission 1 stop/resume and split-army movement regression",
        lambda env: env["has_assets"],
    )
    yield "openage.assets.test"
    yield ("openage.cabextract.test.test", "test CAB archive extraction", lambda env: env["has_assets"])
    yield (
        "openage.convert.processor.conversion.aoc.tests.hp_float_patches",
        "HP upgrades patch the float attribute settings",
    )
    yield "openage.cppinterface.exctranslate_tests.cpp_to_py"
    yield (
        "openage.cppinterface.exctranslate_tests.cpp_to_py_bounce",
        "translates the exception back and forth a few times",
    )
    yield ("openage.nyan.tests.number_typing", "strict int/float typing of nyan members")
    yield "openage.nyan.tests.fqon_bounds"
    yield "openage.convert.value_object.read.media.tests.input_bounds"
    yield "openage.convert.value_object.read.media.tests.slp_input_bounds"
    yield ("openage.testing.misc_cpp.enum", "tests the interface for C++'s util::Enum class")
    yield ("openage.util.fslike.test.test", "test the filesystem abstraction subsystem")
    yield ("openage.util.fslike.cpp_tests.test", "access Python fslikes through C++ paths")
    yield "openage.util.threading.test_concurrent_chain"


def demos_py():
    """
    Yields tuples of (name, description) for all Python demo methods.
    """

    yield ("openage.testing.wallace_golden.case_worker", "isolated Wallace case worker")
    yield ("openage.testing.wallace_golden.run_cases", "selected Wallace cases with timing and parallelism")
    yield (
        "openage.cppinterface.exctranslate_tests.cpp_to_py_demo",
        "translates a C++ exception and its causes to python",
    )
    yield ("openage.log.tests.demo", "demonstrates the translation of Python log messages")
    yield ("openage.convert.service.export.opus.demo.convert", "encodes an opus file from a wave file")
    yield ("openage.event.demo.curvepong", "play pong on steroids through future prediction")
    yield ("openage.gamestate.tests.simulation_demo", "showcases the game simulation")
    yield ("openage.gamestate.multiplayer.client_demo", "join a local TCP match and send a move")
    yield ("openage.pathfinding.tests.path_demo", "showcases the pathfinding system")
    yield ("openage.renderer.tests.renderer_demo", "showcases the renderer")
    yield ("openage.renderer.tests.renderer_stresstest", "stresstests for the renderer")
    yield ("openage.main.tests.engine_demo", "showcases the engine features")
    yield ("openage.main.tests.wallace_mission4_gather_demo", "Wallace Mission 4 live-window automated gathering demo")


def benchmark_py():
    """
    Yields tuples of (name, description) for python benchmark
    methods.
    """

    # TODO Add a real benchmark here, and remove this one
    yield ("openage.testing.benchmark.benchmark_test_function", "Benchmark yourself")


def tests_cpp():
    """
    Yields tuples of (name, description, condition_function)
    for all C++ test methods.

    If no description is required, just the name may be yielded.
    """

    yield (
        "openage::testing::campaign_scoring",
        "original score event accounting",
        lambda env: env["has_assets"],
    )
    yield "openage::testing::island_topology_and_detection"
    yield (
        "openage::testing::water_dock_fishing_and_transport",
        "water routes, fishing, docks and transport",
        lambda env: env["has_assets"],
    )
    yield (
        "openage::testing::market_trade_tribute_and_resign",
        "market exchange, trade, tribute and resignation",
        lambda env: env["has_assets"],
    )
    yield (
        "openage::testing::relic_pickup_deposit_gold_and_drop",
        "monk relic pickup, drop, monastery deposit and passive gold generation",
        lambda env: env["has_assets"],
    )
    yield "openage::testing::ai_action_limits"
    yield "openage::testing::ai_historical_hd_policies"
    yield "openage::testing::ai_autonomous_commerce"
    yield "openage::testing::ai_telemetry_and_spatial"
    yield "openage::testing::ai_observation_cache"
    yield "openage::testing::ai_escrow_invariants"
    yield "openage::testing::ai_gatherer_ratio"
    yield "openage::testing::ai_threat_and_force"
    yield "openage::testing::ai_build_scheduler"
    yield "openage::testing::ai_mission_director"
    yield "openage::testing::ranged_projectile_hit_dodge_and_ai"
    yield "openage::error::tests::assert_flags"
    yield "openage::testing::wildlife_neighbors"
    yield "openage::gamestate::event::tests::construction_schedule"
    yield "openage::testing::nyan_input_bounds"
    yield "openage::renderer::resources::parser::tests::argument_bounds"
    yield "openage::gamestate::event::tests::building_placement_anchor"
    yield "openage::gamestate::event::tests::production_checkpoint"
    yield "openage::gamestate::tests::save_format"
    yield "openage::gamestate::tests::multiplayer_snapshot_codec"
    yield "openage::presenter::multiplayer_client_curve"
    yield (
        "openage::gamestate::tests::multiplayer_seat_views",
        "authoritative movement and per-seat curve visibility",
        lambda env: env["has_assets"],
    )
    yield "openage::testing::replay_codec"
    yield (
        "openage::testing::replay_takeover",
        "native replay recording and takeover preserve an active production queue",
        lambda env: env["has_assets"],
    )
    yield (
        "openage::testing::wildlife_behavior",
        "neutral wildlife movement, combat, capture and villager repair",
        lambda env: env["has_assets"],
    )
    yield "openage::testing::scoring"
    yield "openage::testing::automation_input"
    yield "openage::testing::input_edge_cases"
    yield "openage::testing::mouse_selection_regression"
    yield "openage::testing::gui_source_changes"
    yield "openage::testing::apply_discrete_effect_skips_non_live"
    yield (
        "openage::testing::movement_replanning",
        "dynamic movement detours, retry and stop cancellation",
        lambda env: env["has_assets"],
    )
    yield (
        "openage::testing::pathfinding_octile_and_smoothing",
        "octile A* and LOS string-pulling smoothing",
    )
    yield (
        "openage::testing::tree_felling_and_wood_techs",
        "tree felling to stump, wood tech multipliers, and obstacle release",
        lambda env: env["has_assets"],
    )
    yield (
        "openage::testing::work_approach_front_distance_and_slots",
        "front-facing tight work approach and multi-villager perimeter slots",
        lambda env: env["has_assets"],
    )
    yield (
        "openage::testing::adjacent_resource_gather_slots",
        "adjacent touching resources without gaps and simultaneous multi-villager gathering",
        lambda env: env["has_assets"],
    )
    yield (
        "openage::testing::dense_building_placement_and_corridor_astar",
        "dense edge-to-edge houses and farms, 1-tile corridor A* pathfinding, and farm gather eviction",
        lambda env: env["has_assets"],
    )
    yield (
        "openage::testing::building_placement_and_corridor_edge_cases",
        "flush buildings, map borders, diagonal pinch, S-maze reopen, and farm walkability",
        lambda env: env["has_assets"],
    )
    yield (
        "openage::testing::dynamic_dropoff_selection",
        "automatic switching to newly completed drop-off buildings",
        lambda env: env["has_assets"],
    )
    yield "openage::testing::presenter_without_scenario"
    yield "openage::testing::audio_engine"
    yield "openage::coord::tests::coord"
    yield "openage::datastructure::tests::concurrent_queue"
    yield "openage::datastructure::tests::constexpr_map"
    yield "openage::datastructure::tests::pairing_heap"
    yield "openage::job::tests::test_job_manager"
    yield "openage::path::tests::path_node", "pathfinding"
    yield "openage::path::tests::flow_field", "pathfinding"
    yield "openage::path::tests::grid_from_sectors", "pathfinding"
    yield "openage::path::tests::field_bounds", "pathfinding"
    yield "openage::pyinterface::tests::pyobject"
    yield "openage::pyinterface::tests::err_py_to_cpp"
    yield "openage::renderer::tests::font"
    yield "openage::renderer::tests::font_manager"
    yield "openage::renderer::tests::layer_direction_angle"
    yield "openage::rng::tests::run"
    yield "openage::util::tests::constinit_vector"
    yield "openage::util::tests::enum_"
    yield "openage::util::tests::fixed_point"
    yield "openage::util::tests::init"
    yield "openage::util::tests::matrix"
    yield "openage::util::tests::quaternion"
    yield "openage::util::tests::vector"
    yield "openage::util::tests::siphash"
    yield "openage::util::tests::array_conversion"
    yield "openage::curve::tests::container"
    yield "openage::curve::tests::curve_types"
    yield "openage::event::tests::eventtrigger"
    yield "openage::event::tests::repeat_time_bounds"


def demos_cpp():
    """
    Yields tuples of (name, description) for all C++ demo methods.
    """

    yield ("openage::testing::hud_clicks", "automated pointer checks for the shipped mission HUD")
    yield ("openage::testing::hud_native_clicks", "shipped mission HUD menus in the native Qt window")
    yield ("openage::testing::gui_native_input", "native Qt window pointer and keyboard routing checks")
    yield ("openage::console::tests::render", "prints a few test lines to a buffer, and renders it to stdout")
    yield (
        "openage::console::tests::interactive",
        "showcases console as an interactive terminal on your current tty",
    )
    yield ("openage::presenter::multiplayer_client_demo", "show the local multiplayer seat view")
    yield (
        "openage::presenter::multiplayer_client_input_demo",
        "exercise loopback unit selection and movement",
    )
    yield ("openage::gamestate::tests::multiplayer_loopback", "run a local two-seat TCP match")
    yield ("openage::error::demo", "showcases the openage exceptions, including backtraces")
    yield ("openage::gamestate::tests::activity_demo", "showcases the activity system in the gamestate")
    yield ("openage::input::tests::action_demo", "showcases the low-level input system")
    yield ("openage::log::tests::demo", "showcases the logging system")
    yield ("openage::pyinterface::tests::err_py_to_cpp_demo", "translates a Python exception to C++")
    yield ("openage::pyinterface::tests::pyobject_demo", "a tiny interactive interpreter using PyObjectRef")


def benchmark_cpp():
    """
    Yields tuples of (name, description) for C++ benchmark
    methods.
    """

    yield ("openage::testing::wildlife_spatial", "wildlife indexing and local queries with 14,053 entities")
    yield ("openage::test::benchmark", "Test the benchmark")
