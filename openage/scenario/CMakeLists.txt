# openage scenario python package.
#
# The desktop launcher, scenario tools and tests use this pure Python package.
# The engine consumes the exported Mission Packs directly.
add_py_modules(
	__init__.py
	aoe2_archive.py
	de2_binding.py
	de2_save_map.py
	NOINSTALL dumps.py
	NOINSTALL de2_campaign.py
	NOINSTALL de2_scenario.py
	NOINSTALL ir.py
	NOINSTALL loader.py
	NOINSTALL random_map.py
	NOINSTALL terrain.py
	NOINSTALL validation.py
	NOINSTALL writer.py
)
add_subdirectory(tests)
