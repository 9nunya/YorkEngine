# Built-in vegetation

These assets are embedded in YorkEngine and used by `Grass` and `Forest`.

- `meadow-grass.glb` uses the tiny B mesh from Human’s copy of Poly Haven Grass Medium 01. [Source](https://polyhaven.com/a/grass_medium_01)
- `bermuda-grass.glb` uses the dead A and small A meshes from Poly Haven Grass Bermuda 01. [Source](https://polyhaven.com/a/grass_bermuda_01)
- `celandine.glb` uses the B and D meshes from Poly Haven Celandine 01, which add low leaves and yellow blossoms. [Source](https://polyhaven.com/a/celandine_01)
- `birch.glb` and `small-tree.glb` are Human’s generated trees from York’s `gen_trees.py`. They retain all three variants, four authored LODs per variant, leaf textures with vein normal maps, and separate wood and foliage materials. Meshoptimizer compressed and simplified the geometry with a 0.5% error limit.
- The small trees use AmbientCG Bark016 for their bark maps. [Source](https://ambientcg.com/view?id=Bark016)
- `tree-colliders.json` contains reachable wood segments from Human’s tree generator and the asset IDs used by its existing scenes.

The ground-cover conversions select individual low-poly meshes, resize their diffuse maps, and keep their existing UVs. The Poly Haven and AmbientCG source assets are available under CC0. [Poly Haven license](https://polyhaven.com/license) · [AmbientCG license](https://docs.ambientcg.com/license/)

Use `builtin:birch` or `builtin:small-tree` for `Forest.TreeAsset`. Birch is the default for a new forest. Existing custom asset IDs continue to load through the project asset database.
