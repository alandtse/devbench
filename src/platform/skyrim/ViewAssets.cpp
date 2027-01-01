#include "ViewAssets.h"

#include "AssetFiles.h"
#include "FormIdentity.h"
#include "ViewGeometry.h"
#include "core/CoverageLogic.h"
#include "core/GameText.h"
#include "core/MainThread.h"
#include "core/TextCase.h"
#include "core/ToolRegistry.h"
#include "core/ViewAssetsLogic.h"

#include <RE/B/BGSDistantObjectBlock.h>
#include <RE/B/BGSDistantTreeBlock.h>
#include <RE/B/BGSGrassManager.h>
#include <RE/B/BGSTerrainBlock.h>
#include <RE/B/BGSTerrainManager.h>
#include <RE/B/BGSTerrainNode.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <format>
#include <memory>
#include <span>
#include <unordered_map>

namespace dvb::ViewAssets
{
	namespace
	{
		using namespace std::chrono_literals;
		using Clock = std::chrono::steady_clock;
		using Coverage::Layer;
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		using ViewAssetsLogic::AssetPath;
		using ViewAssetsLogic::Tally;

		constexpr std::size_t   kPictureWidth = 640;
		constexpr std::size_t   kMinPictureHeight = 64;
		constexpr std::size_t   kMaxPictureHeight = 1280;
		constexpr std::size_t   kMaxNodes = 200'000;
		constexpr std::size_t   kMaxShapes = 20'000;
		constexpr std::size_t   kMaxTerrainNodes = 20'000;
		constexpr std::size_t   kMaxParents = 256;
		constexpr auto          kWalkTime = 100ms;  // main thread, once
		constexpr auto          kStepTime = 4ms;    // main thread, per frame
		constexpr auto          kPictureTime = 6s;  // listener thread
		constexpr auto          kFilesTime = 10s;   // listener thread
		constexpr float         kStandInPushBack = 0.01f;
		constexpr const char*   kOutOfTime = "out of time";
		constexpr float         kLandLODDrop = 230.0f;  // the game's vertex shader lowers distant land this far inside the loaded cells
		constexpr float         kCellSize = 4096.0f;
		constexpr std::uint32_t kNone = 0xFFFFFFFF;
		constexpr RE::FormID    kLocalFormMask = 0x00FFFFFF;
		constexpr RE::FormID    kLocalLightFormMask = 0x00000FFF;

		constexpr const char* kReliability =
			"Shares come from drawing the shapes' real triangles into a small picture of its own, so 'hidden' is reliable: something "
			"solid covers every sample. 'visible' and 'partly' are upper bounds: a surface with holes (foliage, fences, hair), glass, "
			"water, smoke or fog hides nothing here, and behindSeeThrough says how much of a solid surface lies behind foliage-like "
			"surfaces and water. 'tooSmall' falls between the samples or shows only its undrawn back. 'unknown' could not be drawn; its rectangle is all there is. A texture's path is "
			"what the engine recorded for it: one a plugin put in the material without a name is reported under the replaced path.";

		enum class Category
		{
			kReference,
			kActor,
			kTree,
			kLand,
			kGrass,
			kLandLOD,
			kObjectLOD,
			kTreeLOD,
			kWater,
			kSky,
			kEffect,
			kOther
		};

		const char* Name(Category a_category)
		{
			switch (a_category) {
			case Category::kReference:
				return "reference";
			case Category::kActor:
				return "actor";
			case Category::kTree:
				return "tree";
			case Category::kLand:
				return "land";
			case Category::kGrass:
				return "grass";
			case Category::kLandLOD:
				return "landLod";
			case Category::kObjectLOD:
				return "objectLod";
			case Category::kTreeLOD:
				return "treeLod";
			case Category::kWater:
				return "water";
			case Category::kSky:
				return "sky";
			case Category::kEffect:
				return "effect";
			default:
				return "other";
			}
		}

		struct LandQuad
		{
			RE::FormID                       cell = 0;
			const float*                     heights = nullptr;  // of its 17 by 17 vertices
			std::size_t                      quad = 0;
			std::vector<RE::TESLandTexture*> textures;  // the quad's default first
		};

		struct Lod
		{
			Category    category = Category::kLandLOD;
			std::string mesh;
			std::string texture;
		};

		struct Texture
		{
			const char* slot;
			std::string path;
			const char* from;  // null when neither the texture nor its set names a file
			bool        loaded = true;
			std::string setPath;  // what the texture set names, when the material holds something else
		};

		struct PluginUse
		{
			std::string      plugin;
			std::string_view use;
		};

		struct Shape
		{
			ViewGeometry::Snapshot snapshot;
			std::uint32_t          object = 0;
			Layer                  layer = Layer::kSolid;
			bool                   twoSided = false;
			bool                   standIn = false;
			bool                   distantLand = false;
			RE::NiBound            bound;
			bool                   drawn = false;  // into the picture, with every triangle it has
			const char*            undrawn = nullptr;
			std::vector<Texture>   textures;
			json                   part;  // of an actor: what the shape belongs to
			std::string            mesh;  // the part's own model
			std::string            headFile;
			std::vector<PluginUse> plugins;
		};

		struct Object
		{
			Category                            category = Category::kOther;
			RE::NiPointer<RE::TESObjectREFR>    ref;
			std::string                         node;
			std::string                         mesh;
			std::string                         lodTexture;
			RE::TESWaterForm*                   water = nullptr;
			RE::FormID                          cell = 0;  // not the cell itself, which can unload before it is described
			std::vector<RE::TESLandTexture*>    landTextures;
			std::vector<std::uint32_t>          shapes;
			std::optional<ScreenBounds::Screen> screen;  // of the shapes that were not drawn
			std::vector<PluginUse>              plugins;
			json                                details;
		};

		struct LoadedLand
		{
			float minX = 0.0f, minY = 0.0f, maxX = 0.0f, maxY = 0.0f;
			bool  any = false;

			void Add(std::int32_t a_cellX, std::int32_t a_cellY)
			{
				const float x = static_cast<float>(a_cellX) * kCellSize;
				const float y = static_cast<float>(a_cellY) * kCellSize;
				minX = any ? std::min(minX, x) : x;
				minY = any ? std::min(minY, y) : y;
				maxX = any ? std::max(maxX, x + kCellSize) : x + kCellSize;
				maxY = any ? std::max(maxY, y + kCellSize) : y + kCellSize;
				any = true;
			}
			bool Holds(const Coverage::Vec3& a_point) const { return any && a_point[0] > minX && a_point[0] < maxX && a_point[1] > minY && a_point[1] < maxY; }
		};

		struct Scene
		{
			ScreenBounds::WorldToCam         camera{};
			float                            nearPlane = 0.0f;
			LoadedLand                       loadedLand;
			std::vector<Shape>               shapes;
			std::vector<Object>              objects;
			std::optional<Coverage::Picture> picture;
			std::vector<std::string>         truncatedBy;
			std::size_t                      nodes = 0;
			std::size_t                      faded = 0;
			std::size_t                      switchedOff = 0;
			std::size_t                      withoutShader = 0;
			bool                             firstPerson = false;
			json                             sky;
			json                             cell;
			std::vector<PluginUse>           plugins;  // of what belongs to no object

			bool Drawn(const Shape& a_shape) const { return a_shape.drawn; }
		};

		std::string TextOf(const char* a_text) { return a_text ? FromGame(a_text) : std::string{}; }

		std::string PluginOf(const RE::TESForm* a_form, std::int32_t a_index)
		{
			const auto* file = a_form ? a_form->GetFile(a_index) : nullptr;
			return file ? FromGame(file->GetFilename()) : std::string{};
		}

		void AddPlugins(std::vector<PluginUse>& a_out, const RE::TESForm* a_form, std::string_view a_use)
		{
			for (auto name : { PluginOf(a_form, 0), PluginOf(a_form, -1) })
				if (!name.empty() && std::ranges::none_of(a_out, [&](const PluginUse& a) { return a.plugin == name && a.use == a_use; }))
					a_out.push_back({ std::move(name), a_use });
		}

		json PathJson(const std::string& a_path) { return a_path.empty() ? json(nullptr) : json(a_path); }

		json IdentifyWithPlugins(const RE::TESForm* a_form)
		{
			if (!a_form)
				return nullptr;
			json       out = IdentifyForm(a_form);
			const auto origin = PluginOf(a_form, 0);
			const auto last = PluginOf(a_form, -1);
			out["plugin"] = origin.empty() ? json(nullptr) : json(origin);
			out["lastPlugin"] = last.empty() ? json(nullptr) : json(last);
			return out;
		}

		std::string ModelOf(const RE::TESForm* a_form)
		{
			if (!a_form)
				return {};
			const char* path = nullptr;
			if (const auto* armor = a_form->As<RE::TESObjectARMO>())
				path = armor->worldModels[0].GetModel();
			else if (const auto* model = a_form->As<RE::TESModel>())
				path = model->GetModel();
			return AssetPath(TextOf(path), "meshes");
		}

		RE::TESObjectREFR* OwnReference(RE::NiAVObject* a_object)
		{
			return REL::RelocateMember<RE::TESObjectREFR*>(a_object, 0x0F8, 0x110);
		}

		RE::NiAVObject* Topmost(RE::NiAVObject* a_object)
		{
			for (std::size_t i = 0; a_object && a_object->parent && i < kMaxParents; ++i)
				a_object = a_object->parent;
			return a_object;
		}

		using LandIndex = std::unordered_map<const RE::NiAVObject*, LandQuad>;
		using LodIndex = std::unordered_map<const RE::NiAVObject*, Lod>;
		using WaterIndex = std::unordered_map<const RE::NiAVObject*, RE::TESWaterForm*>;

		void AddLand(RE::TESObjectCELL* a_cell, LandIndex& a_out)
		{
			auto* land = a_cell ? a_cell->GetRuntimeData().cellLand : nullptr;
			auto* data = land ? land->loadedData : nullptr;
			if (!data)
				return;
			for (std::size_t quad = 0; quad < 4; ++quad) {
				// What is drawn hangs under the quad's node; data->geom is another copy for three of the four quads.
				const RE::NiAVObject* shape = nullptr;
				if (auto* node = data->mesh[quad])
					for (const auto& child : node->GetChildren())
						if (child && !shape)
							shape = child->AsGeometry();
				if (!shape)
					continue;
				auto& entry = a_out[shape];
				entry.heights = data->heights[quad];
				entry.quad = quad;
				entry.cell = a_cell->GetFormID();
				entry.textures.push_back(data->defQuadTextures[quad]);
				for (auto* texture : data->quadTextures[quad])
					if (texture && std::ranges::find(entry.textures, texture) == entry.textures.end())
						entry.textures.push_back(texture);
			}
		}

		LandIndex IndexLand(LoadedLand& a_loaded)
		{
			LandIndex   out;
			const auto* tes = RE::TES::GetSingleton();
			const auto* grid = tes ? tes->gridCells : nullptr;
			if (grid && !tes->interiorCell)
				for (std::uint32_t x = 0; x < grid->length; ++x)
					for (std::uint32_t y = 0; y < grid->length; ++y) {
						auto* cell = grid->GetCell(x, y);
						AddLand(cell, out);
						if (const auto* at = cell && cell->IsAttached() ? cell->GetCoordinates() : nullptr)
							a_loaded.Add(at->cellX, at->cellY);
					}
			return out;
		}

		// The engine's own test: in any other state another thread may still be filling the block.
		template <class Layer>
		auto* LoadedBlock(const Layer* a_layer)
		{
			const auto state = a_layer ? (a_layer->flags >> 28) & 7 : 0;
			return state == 3 || state == 4 ? a_layer->block : nullptr;
		}

		LodIndex IndexTerrain(std::vector<std::string>& a_truncatedBy)
		{
			LodIndex    out;
			const auto* manager = RE::BGSTerrainManager::GetActiveManager();
			const auto* world = manager ? manager->worldSpace : nullptr;
			if (!world || !manager->rootNode)
				return out;
			const auto                             name = TextOf(world->GetFormEditorID());
			std::vector<const RE::BGSTerrainNode*> stack{ manager->rootNode };
			for (std::size_t visited = 0; !stack.empty() && visited < kMaxTerrainNodes; ++visited) {
				const auto* node = stack.back();
				stack.pop_back();
				if (!node)
					continue;
				// CommonLib declares four pointers here; the engine keeps the four nodes themselves, one after another.
				if (const auto* children = reinterpret_cast<const RE::BGSTerrainNode*>(node->children))
					for (std::size_t i = 0; i < 4; ++i)
						stack.push_back(children + i);
				const auto at = std::format("{}.{}.{}", node->GetLODLevel(), node->baseCellX, node->baseCellY);
				if (const auto* objects = reinterpret_cast<const RE::BGSDistantObjectBlock*>(LoadedBlock(node->objects)); objects && objects->node)
					out[objects->node.get()] = { Category::kObjectLOD, std::format("meshes\\terrain\\{0}\\objects\\{0}.{1}.bto", name, at), {} };
				if (const auto* block = LoadedBlock(node->terrain); block && block->land) {
					const auto file = std::format("terrain\\{0}\\{0}.{1}", name, at);
					out[block->land] = { Category::kLandLOD, "meshes\\" + file + ".btr", "textures\\" + file + ".dds" };
				}
				if (const auto* trees = LoadedBlock(node->trees))
					for (const auto* group : trees->treeGroups)
						if (group && group->geometry)
							out[group->geometry.get()] = { Category::kTreeLOD, {}, std::format("textures\\terrain\\{0}\\trees\\{0}TreeLOD.dds", name) };
			}
			if (!stack.empty())
				a_truncatedBy.push_back("terrainNodes");
			return out;
		}

		WaterIndex IndexWater()
		{
			WaterIndex out;
			auto*      system = RE::TESWaterSystem::GetSingleton();
			if (!system)
				return out;
			const RE::BSSpinLockGuard guard{ system->lock };
			for (const auto& object : system->waterObjects)
				if (object && object->shape)
					out[object->shape.get()] = object->waterType;
			return out;
		}

		Layer LayerOf(RE::BSGeometry* a_geometry, RE::BSShaderProperty* a_shader, bool a_fading)
		{
			if (netimmerse_cast<RE::BSWaterShaderProperty*>(a_shader))
				return Layer::kSeeThrough;
			if (!netimmerse_cast<RE::BSLightingShaderProperty*>(a_shader))
				return Layer::kOverlay;
			if (a_shader->flags.any(Flag::kDecal, Flag::kDynamicDecal, Flag::kRefraction, Flag::kTempRefraction) || a_shader->flags.none(Flag::kZBufferWrite))
				return Layer::kOverlay;
			if (const auto* alpha = a_geometry->GetGeometryRuntimeData().alphaProperty.get()) {
				if (alpha->GetAlphaTesting())
					return Layer::kSeeThrough;
				if (alpha->GetAlphaBlending())
					return Layer::kOverlay;
			}
			return a_fading ? Layer::kSeeThrough : Layer::kSolid;
		}

		Category CategoryOf(RE::BSShaderProperty* a_shader)
		{
			if (netimmerse_cast<RE::BSSkyShaderProperty*>(a_shader))
				return Category::kSky;
			if (netimmerse_cast<RE::BSWaterShaderProperty*>(a_shader))
				return Category::kWater;
			if (netimmerse_cast<RE::BSGrassShaderProperty*>(a_shader))
				return Category::kGrass;
			if (netimmerse_cast<RE::BSDistantTreeShaderProperty*>(a_shader))
				return Category::kTreeLOD;
			if (a_shader->flags.any(Flag::kLODLandscape))
				return Category::kLandLOD;
			if (a_shader->flags.any(Flag::kLODObjects, Flag::kHDLODObjects))
				return Category::kObjectLOD;
			return netimmerse_cast<RE::BSLightingShaderProperty*>(a_shader) ? Category::kOther : Category::kEffect;
		}

		std::optional<ScreenBounds::Screen> ScreenOf(const ScreenBounds::WorldToCam& a_camera, const RE::NiPoint3& a_center, const RE::NiPoint3& a_half)
		{
			constexpr std::array<ScreenBounds::Vec3, 3> kUpright{ { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } } };
			return ScreenBounds::Project(a_camera, ScreenBounds::Corners({ -a_half.x, -a_half.y, -a_half.z }, { a_half.x, a_half.y, a_half.z }, kUpright, 1.0f, { a_center.x, a_center.y, a_center.z }));
		}

		std::optional<ScreenBounds::Screen> RoundBound(const ScreenBounds::WorldToCam& a_camera, const RE::NiBound& a_bound)
		{
			return ScreenOf(a_camera, a_bound.center, { a_bound.radius, a_bound.radius, a_bound.radius });
		}

		void Join(std::optional<ScreenBounds::Screen>& a_into, const std::optional<ScreenBounds::Screen>& a_other)
		{
			if (!a_other)
				return;
			if (!a_into) {
				a_into = a_other;
				return;
			}
			for (std::size_t axis = 0; axis < 2; ++axis) {
				a_into->min[axis] = std::min(a_into->min[axis], a_other->min[axis]);
				a_into->max[axis] = std::max(a_into->max[axis], a_other->max[axis]);
			}
			a_into->nearest = std::min(a_into->nearest, a_other->nearest);
		}

		class Walker
		{
		public:
			Walker(Scene& a_scene, Clock::time_point a_start) :
				m_scene(a_scene), m_start(a_start), m_land(IndexLand(a_scene.loadedLand)), m_lod(IndexTerrain(a_scene.truncatedBy)), m_water(IndexWater()) {}

			void Walk(std::vector<RE::NiAVObject*> a_roots)
			{
				// GetLODRoot() has no address in VR, so distant land is reached from its own blocks.
				for (const auto& [object, lod] : m_lod)
					if (auto* root = Topmost(const_cast<RE::NiAVObject*>(object)); root != object && std::ranges::find(a_roots, root) == a_roots.end())
						a_roots.push_back(root);
				for (auto* root : a_roots)
					m_stack.push_back({ root, nullptr, false });
				while (!m_stack.empty()) {
					if (m_scene.nodes >= kMaxNodes)
						return m_scene.truncatedBy.push_back("nodes");
					if (m_scene.shapes.size() >= kMaxShapes)
						return m_scene.truncatedBy.push_back("shapes");
					if (Clock::now() - m_start > kWalkTime)
						return m_scene.truncatedBy.push_back("walkTime");
					++m_scene.nodes;
					const auto entry = m_stack.back();
					m_stack.pop_back();
					Visit(entry.object, entry.ref, entry.fading);
				}
			}

		private:
			struct Entry
			{
				RE::NiAVObject*    object;
				RE::TESObjectREFR* ref;
				bool               fading;
			};

			void Visit(RE::NiAVObject* a_object, RE::TESObjectREFR* a_ref, bool a_fading)
			{
				if (a_object->GetAppCulled())
					return;
				const auto& bound = a_object->worldBound;
				if (bound.radius > 0.0f && a_object->GetFlags().none(RE::NiAVObject::Flag::kAlwaysDraw) && !Coverage::SphereInView(m_scene.camera, { bound.center.x, bound.center.y, bound.center.z }, bound.radius))
					return;
				if (auto* own = OwnReference(a_object))
					a_ref = own;
				if (auto* geometry = a_object->AsGeometry())
					return AddShape(geometry, a_ref, a_fading);
				auto* node = a_object->AsNode();
				if (!node)
					return;
				if (auto* fade = a_object->AsFadeNode()) {
					const float amount = fade->GetRuntimeData().currentFade;
					const bool  ignored = fade->GetFlags().any(RE::NiAVObject::Flag::kIgnoreFade);
					if (!ignored && (amount <= 0.0f || fade->fadeAmount == 0.0f)) {
						++m_scene.faded;
						return;
					}
					a_fading = a_fading || (!ignored && amount < 1.0f);
				}
				auto& children = node->GetChildren();
				if (a_object->AsSwitchNode()) {
					const auto active = REL::RelocateMember<std::int32_t>(a_object, 0x12C, 0x154);
					if (active >= 0 && active < static_cast<std::int32_t>(children.free_idx()))
						if (const auto& child = children[static_cast<std::uint16_t>(active)])
							m_stack.push_back({ child.get(), a_ref, a_fading });
					return;
				}
				// free_idx(), not size(): size() skips null slots, so indexing up to it misses the children after one.
				for (auto i = children.free_idx(); i > 0; --i)
					if (const auto& child = children[i - 1])
						m_stack.push_back({ child.get(), a_ref, a_fading });
			}

			void AddShape(RE::BSGeometry* a_geometry, RE::TESObjectREFR* a_ref, bool a_fading)
			{
				auto* shader = a_geometry->GetGeometryRuntimeData().shaderProperty.get();
				if (!shader) {
					++m_scene.withoutShader;
					return;
				}
				Shape shape;
				auto  category = CategoryOf(shader);
				shape.layer = LayerOf(a_geometry, shader, a_fading);
				shape.twoSided = shader->flags.any(Flag::kTwoSided);
				shape.standIn = category == Category::kObjectLOD;
				shape.distantLand = category == Category::kLandLOD;
				shape.bound = a_geometry->worldBound;

				auto*      instanced = netimmerse_cast<RE::BSMultiStreamInstanceTriShape*>(a_geometry);
				const bool sky = category == Category::kSky;
				if (sky) {
					shape.undrawn = "sky";
				} else if (instanced) {
					shape.undrawn = "instanced";
				} else {
					const auto land = m_land.find(a_geometry);
					shape.snapshot = land != m_land.end() ? ViewGeometry::TakeLand(a_geometry, std::span<const float, 289>(land->second.heights, 289), land->second.quad) :
					                                        ViewGeometry::Take(a_geometry);
					shape.undrawn = shape.snapshot.unreadable;
					if (shape.undrawn && std::string_view(shape.undrawn) == "all segments off") {
						++m_scene.switchedOff;
						return;
					}
				}
				shape.snapshot.geometry.reset(a_geometry);

				std::optional<ScreenBounds::Screen> screen;
				if (instanced) {
					screen = InstancesOnScreen(*instanced);
					if (!screen)
						return;
				} else if (shape.undrawn && !sky) {
					screen = RoundBound(m_scene.camera, shape.bound);
					if (shape.bound.radius > 0.0f && (!screen || !ScreenBounds::InFrame(*screen)))
						return;
				}

				shape.object = ObjectFor(a_geometry, a_ref, category);
				auto& object = m_scene.objects[shape.object];
				Join(object.screen, screen);
				object.shapes.push_back(static_cast<std::uint32_t>(m_scene.shapes.size()));
				m_scene.shapes.push_back(std::move(shape));
			}

			std::optional<ScreenBounds::Screen> InstancesOnScreen(RE::BSMultiStreamInstanceTriShape& a_shape) const
			{
				std::optional<ScreenBounds::Screen> out;
				for (const auto* group : a_shape.GetMultiStreamTrishapeRuntimeData().instanceGroups) {
					if (!group || !group->isVisible || group->instanceCount == 0)
						continue;
					const auto screen = ScreenOf(m_scene.camera, group->center, group->size);
					if (screen && ScreenBounds::InFrame(*screen))
						Join(out, screen);
				}
				return out;
			}

			LodIndex::const_iterator LodOf(const RE::NiAVObject* a_object) const
			{
				for (std::size_t i = 0; a_object && i < kMaxParents; ++i, a_object = a_object->parent)
					if (const auto it = m_lod.find(a_object); it != m_lod.end())
						return it;
				return m_lod.end();
			}

			std::uint32_t ObjectFor(RE::BSGeometry* a_geometry, RE::TESObjectREFR* a_ref, Category a_category)
			{
				Object      made;
				const void* key = a_geometry->parent;
				made.category = a_category;
				if (const auto land = m_land.find(a_geometry); land != m_land.end()) {
					key = a_geometry;
					made.category = Category::kLand;
					made.cell = land->second.cell;
					made.landTextures = land->second.textures;
				} else if (const auto lod = a_ref ? m_lod.end() : LodOf(a_geometry); lod != m_lod.end()) {
					key = lod->first;
					made.category = lod->second.category;
					made.mesh = lod->second.mesh;
					made.lodTexture = lod->second.texture;
				} else if (a_category == Category::kWater) {
					const auto water = m_water.find(a_geometry);
					made.water = water != m_water.end() ? water->second : nullptr;
					if (made.water)
						key = made.water;
				} else if (a_category == Category::kSky) {
					key = &m_scene.sky;
				} else if (a_category == Category::kGrass) {
					key = a_geometry;
				} else if (a_ref) {
					key = a_ref;
					made.ref.reset(a_ref);
					const auto* base = a_ref->GetBaseObject();
					made.category = a_ref->As<RE::Actor>()                            ? Category::kActor :
					                base && base->GetFormType() == RE::FormType::Tree ? Category::kTree :
					                                                                    Category::kReference;
				}
				const auto [it, added] = m_objects.try_emplace(key, static_cast<std::uint32_t>(m_scene.objects.size()));
				if (added) {
					if (!made.ref)
						made.node = TextOf(a_geometry->parent ? a_geometry->parent->name.c_str() : nullptr);
					m_scene.objects.push_back(std::move(made));
				}
				return it->second;
			}

			Scene&                                         m_scene;
			Clock::time_point                              m_start;
			LandIndex                                      m_land;
			LodIndex                                       m_lod;
			WaterIndex                                     m_water;
			std::vector<Entry>                             m_stack;
			std::unordered_map<const void*, std::uint32_t> m_objects;
		};

		void ReadSurroundings(Scene& a_scene)
		{
			const auto* player = RE::PlayerCharacter::GetSingleton();
			if (auto* cell = player ? player->GetParentCell() : nullptr) {
				a_scene.cell = IdentifyWithPlugins(cell);
				AddPlugins(a_scene.plugins, cell, "cell");
				if (cell->IsInteriorCell())
					AddPlugins(a_scene.plugins, cell->GetRuntimeData().lightingTemplate, "lighting");
			}
			const auto* sky = RE::Sky::GetSingleton();
			if (!sky)
				return;
			a_scene.sky = json{
				{ "weather", IdentifyWithPlugins(sky->currentWeather) },
				{ "lastWeather", IdentifyWithPlugins(sky->lastWeather) },
				{ "climate", IdentifyWithPlugins(sky->currentClimate) },
			};
			for (const RE::TESForm* form : { static_cast<const RE::TESForm*>(sky->currentWeather), static_cast<const RE::TESForm*>(sky->lastWeather), static_cast<const RE::TESForm*>(sky->currentClimate) })
				AddPlugins(a_scene.plugins, form, "sky");
		}

		void ReadScene(Scene& a_scene)
		{
			const auto start = Clock::now();
			a_scene.camera = WorldCamera();
			a_scene.nearPlane = RE::Main::WorldRootCamera()->GetNearPlane();
			const auto* camera = RE::PlayerCamera::GetSingleton();
			a_scene.firstPerson = camera && camera->IsInFirstPerson() && !REL::Module::IsVR();
			ReadSurroundings(a_scene);
			std::vector<RE::NiAVObject*> roots;
			const auto                   add = [&](RE::NiAVObject* a_object) {
				auto* root = Topmost(a_object);
				if (root && std::ranges::find(roots, root) == roots.end())
					roots.push_back(root);
			};
			add(RE::Main::WorldRootNode());
			if (const auto* sky = RE::Sky::GetSingleton())
				add(sky->root.get());
			if (roots.empty())
				throw ToolError(503, "no scene (no loaded world?)");
			Walker(a_scene, start).Walk(std::move(roots));
		}

		void TakePicture(Scene& a_scene)
		{
			const auto height = static_cast<std::size_t>(std::lround(static_cast<double>(kPictureWidth) / Coverage::AspectRatio(a_scene.camera)));
			auto&      picture = a_scene.picture.emplace(a_scene.camera, kPictureWidth, std::clamp(height, kMinPictureHeight, kMaxPictureHeight),
				a_scene.shapes.size(), a_scene.objects.size(), a_scene.nearPlane);

			const auto start = Clock::now();
			const auto surfaceOf = [&](std::uint32_t a_shape) {
				const auto& shape = a_scene.shapes[a_shape];
				return Coverage::Surface{ a_shape, shape.object, shape.layer, shape.twoSided, shape.standIn ? kStandInPushBack : 0.0f };
			};
			const auto late = [&] {
				if (Clock::now() - start <= kPictureTime)
					return false;
				if (std::ranges::find(a_scene.truncatedBy, "pictureTime") == a_scene.truncatedBy.end())
					a_scene.truncatedBy.push_back("pictureTime");
				return true;
			};
			const auto skip = [&](Object& a_object, Shape& a_shape) {
				a_shape.drawn = false;
				a_shape.undrawn = kOutOfTime;
				Join(a_object.screen, RoundBound(a_scene.camera, a_shape.bound));
			};
			const auto read = [&](Shape& a_shape) {
				auto meshes = ViewGeometry::Read(a_shape.snapshot);
				if (a_shape.distantLand)
					for (auto& mesh : meshes)
						for (auto& point : mesh.points)
							if (a_scene.loadedLand.Holds(point))
								point[2] -= kLandLODDrop;
				return meshes;
			};
			for (auto& object : a_scene.objects) {
				for (const auto index : object.shapes) {
					auto& shape = a_scene.shapes[index];
					if (shape.undrawn)
						continue;
					if (late()) {
						skip(object, shape);
						continue;
					}
					const auto meshes = read(shape);
					shape.undrawn = shape.snapshot.unreadable;
					if (shape.undrawn)
						Join(object.screen, RoundBound(a_scene.camera, shape.bound));
					shape.drawn = !shape.undrawn;
					if (!std::ranges::all_of(meshes, [&](const auto& mesh) { return picture.Draw(surfaceOf(index), mesh.points, mesh.indices, late); }))
						skip(object, shape);
				}
			}
			picture.Settle();
			for (auto& object : a_scene.objects) {
				for (const auto index : object.shapes) {
					auto& shape = a_scene.shapes[index];
					if (!shape.drawn || shape.layer == Layer::kSolid || picture.Shapes()[index].drawn == 0)
						continue;
					if (late()) {
						skip(object, shape);
						continue;
					}
					const auto meshes = read(shape);
					if (shape.snapshot.unreadable) {
						shape.drawn = false;
						shape.undrawn = shape.snapshot.unreadable;
					}
					if (!std::ranges::all_of(meshes, [&](const auto& mesh) { return picture.Overlay(surfaceOf(index), mesh.points, mesh.indices, late); }))
						skip(object, shape);
				}
			}
			picture.Finish();
		}

		const char* FeatureName(RE::BSShaderMaterial::Feature a_feature)
		{
			using Feature = RE::BSShaderMaterial::Feature;
			switch (a_feature) {
			case Feature::kDefault:
				return "default";
			case Feature::kEnvironmentMap:
				return "environmentMap";
			case Feature::kGlowMap:
				return "glowMap";
			case Feature::kParallax:
				return "parallax";
			case Feature::kFaceGen:
				return "faceGen";
			case Feature::kFaceGenRGBTint:
				return "faceGenTint";
			case Feature::kHairTint:
				return "hairTint";
			case Feature::kParallaxOcc:
				return "parallaxOcclusion";
			case Feature::kMultiTexLand:
				return "landscape";
			case Feature::kLODLand:
				return "landLod";
			case Feature::kMultilayerParallax:
				return "multilayerParallax";
			case Feature::kTreeAnim:
				return "treeAnim";
			case Feature::kMultiIndexTriShapeSnow:
				return "snow";
			case Feature::kLODObjectsHD:
				return "objectLodHd";
			case Feature::kEye:
				return "eye";
			case Feature::kCloud:
				return "cloud";
			case Feature::kLODLandNoise:
				return "landLodNoise";
			case Feature::kMultiTexLandLODBlend:
				return "landscapeLodBlend";
			default:
				return "other";
			}
		}

		// The texture set's slots as the game's materials read them; CommonLib's BSTextureSet::Texture names some of them wrongly.
		enum Slot : std::uint32_t
		{
			kDiffuse = 0,
			kNormal = 1,
			kGlowOrSoft = 2,
			kHeightOrDetail = 3,
			kEnvironment = 4,
			kEnvironmentMask = 5,
			kLayerOrTint = 6,
			kBacklightOrSpecular = 7
		};

		class MaterialReader
		{
		public:
			explicit MaterialReader(std::vector<Texture>& a_out, RE::BSTextureSet* a_set = nullptr) :
				m_out(a_out), m_set(a_set) {}

			void Add(const char* a_name, const RE::NiTexture* a_texture, std::optional<Slot> a_slot = std::nullopt, const char* a_recorded = nullptr)
			{
				if (!a_texture)
					return;
				Texture    out{ .slot = a_name };
				const auto name = TextOf(a_texture->name.c_str());
				const bool standIn = name.starts_with("BSShader_Def");  // made by the engine, for a slot without a file
				if (!standIn)
					out.path = AssetPath(name, "textures");
				auto set = a_slot && m_set ? AssetPath(TextOf(m_set->GetTexturePath(static_cast<RE::BSTextureSet::Texture>(*a_slot))), "textures") : std::string{};
				if (a_recorded)
					set = AssetPath(TextOf(a_recorded), "textures");
				if (standIn) {
					out.from = "engineDefault";
					out.setPath = std::move(set);
				} else if (!out.path.empty()) {
					out.from = "texture";
					if (!set.empty() && !EqualsNoCase(out.path, set))
						out.setPath = std::move(set);
				} else {
					out.from = set.empty() ? nullptr : a_recorded ? "material" :
					                                                "textureSet";
					out.path = std::move(set);
				}
				if (const auto* source = netimmerse_cast<const RE::NiSourceTexture*>(a_texture))
					out.loaded = source->rendererTexture != nullptr;
				m_out.push_back(std::move(out));
			}

		private:
			std::vector<Texture>& m_out;
			RE::BSTextureSet*     m_set;
		};

		void ReadLighting(RE::BSShaderProperty* a_shader, RE::BSLightingShaderMaterialBase* a_material, std::vector<Texture>& a_out)
		{
			using Feature = RE::BSShaderMaterial::Feature;
			MaterialReader reader(a_out, a_material->textureSet.get());
			const auto     feature = a_material->GetFeature();
			if (feature == Feature::kMultiTexLand || feature == Feature::kMultiTexLandLODBlend)
				return;  // its layers have no names; the land textures of the quad do
			reader.Add("diffuse", a_material->diffuseTexture.get(), kDiffuse);
			reader.Add("normal", a_material->normalTexture.get(), kNormal);
			if (a_shader->flags.any(Flag::kSoftLighting, Flag::kRimLighting))
				reader.Add("rimSoft", a_material->rimSoftLightingTexture.get(), kGlowOrSoft);
			if (a_shader->flags.any(Flag::kBackLighting, Flag::kModelSpaceNormals))
				reader.Add(a_shader->flags.any(Flag::kModelSpaceNormals) ? "specular" : "backlight", a_material->specularBackLightingTexture.get(), kBacklightOrSpecular);
			switch (feature) {
			case Feature::kEnvironmentMap:
				{
					const auto* m = static_cast<RE::BSLightingShaderMaterialEnvmap*>(a_material);
					reader.Add("environment", m->envTexture.get(), kEnvironment);
					reader.Add("environmentMask", m->envMaskTexture.get(), kEnvironmentMask);
					break;
				}
			case Feature::kEye:
				{
					const auto* m = static_cast<RE::BSLightingShaderMaterialEye*>(a_material);
					reader.Add("environment", m->envTexture.get(), kEnvironment);
					reader.Add("environmentMask", m->envMaskTexture.get(), kEnvironmentMask);
					break;
				}
			case Feature::kGlowMap:
				reader.Add("glow", static_cast<RE::BSLightingShaderMaterialGlowmap*>(a_material)->glowTexture.get(), kGlowOrSoft);
				break;
			case Feature::kParallax:
				reader.Add("height", static_cast<RE::BSLightingShaderMaterialParallax*>(a_material)->heightTexture.get(), kHeightOrDetail);
				break;
			case Feature::kParallaxOcc:
				reader.Add("height", static_cast<RE::BSLightingShaderMaterialParallaxOcc*>(a_material)->heightTexture.get(), kHeightOrDetail);
				break;
			case Feature::kMultilayerParallax:
				{
					const auto* m = static_cast<RE::BSLightingShaderMaterialMultiLayerParallax*>(a_material);
					reader.Add("layer", m->layerTexture.get(), kLayerOrTint);
					reader.Add("environment", m->envTexture.get(), kEnvironment);
					reader.Add("environmentMask", m->envMaskTexture.get(), kEnvironmentMask);
					break;
				}
			case Feature::kFaceGen:
				{
					const auto* m = static_cast<RE::BSLightingShaderMaterialFacegen*>(a_material);
					reader.Add("tint", m->tintTexture.get(), kLayerOrTint);
					reader.Add("detail", m->detailTexture.get(), kHeightOrDetail);
					reader.Add("subsurface", m->subsurfaceTexture.get(), kGlowOrSoft);
					break;
				}
			case Feature::kLODLand:
			case Feature::kLODLandNoise:
				{
					const auto* m = static_cast<RE::BSLightingShaderMaterialLODLandscape*>(a_material);
					reader.Add("parentDiffuse", m->parentDiffuseTexture.get());
					reader.Add("parentNormal", m->parentNormalTexture.get());
					reader.Add("noise", m->landscapeNoiseTexture.get());
					break;
				}
			default:
				break;
			}
		}

		void ReadTextures(RE::BSShaderProperty* a_shader, std::vector<Texture>& a_out)
		{
			MaterialReader reader(a_out);
			if (const auto* sky = netimmerse_cast<RE::BSSkyShaderProperty*>(a_shader)) {
				reader.Add("base", sky->pBaseTexture);
				reader.Add("blend", sky->pBlendTexture);
				return;
			}
			auto* material = a_shader->GetBaseMaterial();
			if (!material)
				return;
			if (netimmerse_cast<RE::BSLightingShaderProperty*>(a_shader)) {
				ReadLighting(a_shader, static_cast<RE::BSLightingShaderMaterialBase*>(material), a_out);
			} else if (netimmerse_cast<RE::BSEffectShaderProperty*>(a_shader)) {
				const auto* effect = static_cast<RE::BSEffectShaderMaterial*>(material);
				reader.Add("source", effect->sourceTexture.get(), std::nullopt, effect->sourceTexturePath.c_str());
				reader.Add("greyscale", effect->greyscaleTexture.get(), std::nullopt, effect->greyscaleTexturePath.c_str());
			} else if (netimmerse_cast<RE::BSWaterShaderProperty*>(a_shader)) {
				const auto* water = static_cast<RE::BSWaterShaderMaterial*>(material);
				reader.Add("reflection", water->staticReflectionTexture.get());
				reader.Add("normal1", water->normalTexture1.get());
				reader.Add("normal2", water->normalTexture2.get());
				reader.Add("normal3", water->normalTexture3.get());
				reader.Add("normal4", water->normalTexture4.get());
			} else {
				reader.Add("base", a_shader->GetBaseTexture());
			}
		}

		RE::BGSTextureSet* RecordOf(RE::BSShaderProperty* a_shader)
		{
			auto* material = netimmerse_cast<RE::BSLightingShaderProperty*>(a_shader) ? a_shader->GetBaseMaterial() : nullptr;
			auto* set = material ? static_cast<RE::BSLightingShaderMaterialBase*>(material)->textureSet.get() : nullptr;
			return set ? skyrim_cast<RE::BGSTextureSet*>(set) : nullptr;
		}

		std::string ShaderName(const RE::BSShaderProperty* a_shader)
		{
			const auto*      rtti = a_shader->GetRTTI();
			std::string_view name = rtti && rtti->GetName() ? rtti->GetName() : "";
			if (name.starts_with("BS"))
				name.remove_prefix(2);
			if (name.ends_with("ShaderProperty"))
				name.remove_suffix(std::string_view("ShaderProperty").size());
			return std::string(name);
		}

		const RE::BGSHeadPart* HeadPartNamed(const std::string& a_name)
		{
			static const auto index = [] {
				std::unordered_map<std::string, const RE::BGSHeadPart*> out;
				if (auto* data = RE::TESDataHandler::GetSingleton())
					for (const auto* part : data->GetFormArray<RE::BGSHeadPart>())
						if (part && !part->formEditorID.empty())
							out.emplace(part->formEditorID.c_str(), part);
				return out;
			}();
			const auto it = index.find(a_name);
			return it != index.end() ? it->second : nullptr;
		}

		// Where the game looks for the head the Creation Kit exported for an NPC. Empty for one that has none, such as the player.
		std::string HeadFileOf(RE::Actor* a_actor)
		{
			const auto* npc = a_actor->GetActorBase();
			for (std::size_t i = 0; npc && npc->faceNPC && i < kMaxParents; ++i)
				npc = npc->faceNPC;
			const auto* file = npc && !a_actor->IsPlayerRef() ? npc->GetFile(0) : nullptr;
			if (!file)
				return {};
			const auto mask = file->IsLight() ? kLocalLightFormMask : kLocalFormMask;
			return std::format("meshes\\actors\\character\\facegendata\\facegeom\\{}\\{:08X}.nif", FromGame(file->GetFilename()), npc->GetFormID() & mask);
		}

		const RE::BIPOBJECT* WornPartOf(const RE::NiAVObject* a_shape, const RE::BipedAnim& a_biped)
		{
			std::size_t steps = 0;
			for (const auto* node = a_shape; node && steps < kMaxParents; node = node->parent, ++steps)
				for (const auto* list : { &a_biped.objects, &a_biped.bufferedObjects })
					for (const auto& worn : *list)
						if (worn.partClone.get() == node)
							return &worn;
			return nullptr;
		}

		void ReadActorPart(RE::Actor* a_actor, Shape& a_shape)
		{
			const auto* geometry = a_shape.snapshot.geometry.get();
			const auto& biped = a_actor->GetBiped();
			if (const auto* worn = biped ? WornPartOf(geometry, *biped) : nullptr) {
				a_shape.mesh = worn->part ? AssetPath(TextOf(worn->part->GetModel()), "meshes") : std::string{};
				a_shape.part = json{
					{ "kind", worn->item && worn->item == a_actor->GetSkin() ? "skin" : "worn" },
					{ "item", IdentifyWithPlugins(worn->item) },
					{ "addon", IdentifyWithPlugins(worn->addon) },
				};
				AddPlugins(a_shape.plugins, worn->item, "worn");
				AddPlugins(a_shape.plugins, worn->addon, "worn");
				return;
			}
			std::size_t steps = 0;
			for (const RE::NiAVObject* node = geometry; node && steps < kMaxParents; node = node->parent, ++steps) {
				if (!netimmerse_cast<const RE::BSFaceGenNiNode*>(node))
					continue;
				const auto* head = HeadPartNamed(geometry->name.c_str() ? geometry->name.c_str() : "");
				a_shape.mesh = head ? AssetPath(TextOf(head->GetModel()), "meshes") : std::string{};
				const auto file = HeadFileOf(a_actor);
				a_shape.part = json{
					{ "kind", "head" },
					{ "headPart", IdentifyWithPlugins(head) },
					{ "headFile", PathJson(file) },
				};
				a_shape.headFile = file;
				AddPlugins(a_shape.plugins, head, "head");
				return;
			}
		}

		json LandTextureJson(RE::TESLandTexture* a_texture)
		{
			if (!a_texture)
				return json{ { "form", nullptr }, { "textureSet", nullptr }, { "grass", json::array() } };
			json grass = json::array();
			for (const auto* plant : a_texture->textureGrassList)
				if (plant)
					grass.push_back({ { "form", IdentifyWithPlugins(plant) }, { "mesh", PathJson(AssetPath(TextOf(plant->GetModel()), "meshes")) } });
			return json{ { "form", IdentifyWithPlugins(a_texture) }, { "textureSet", IdentifyWithPlugins(a_texture->textureSet) }, { "grass", std::move(grass) } };
		}

		void ReadLandTextures(const Object& a_object, std::vector<Texture>& a_out)
		{
			for (const auto* land : a_object.landTextures) {
				auto* set = land ? static_cast<RE::BSTextureSet*>(land->textureSet) : nullptr;
				if (!set)
					continue;
				for (const auto [name, slot] : { std::pair{ "diffuse", kDiffuse }, std::pair{ "normal", kNormal } })
					if (auto path = AssetPath(TextOf(set->GetTexturePath(static_cast<RE::BSTextureSet::Texture>(slot))), "textures"); !path.empty())
						a_out.push_back({ .slot = name, .path = std::move(path), .from = "landTexture" });
			}
		}

		void ReadShape(Scene& a_scene, Shape& a_shape)
		{
			auto&       object = a_scene.objects[a_shape.object];
			const auto* geometry = a_shape.snapshot.geometry.get();
			auto*       shader = geometry->GetGeometryRuntimeData().shaderProperty.get();
			if (shader) {
				ReadTextures(shader, a_shape.textures);
				AddPlugins(a_shape.plugins, RecordOf(shader), "textureSet");
			}
			if (object.category == Category::kLand)
				ReadLandTextures(object, a_shape.textures);
			if (!object.lodTexture.empty())
				for (auto& texture : a_shape.textures)
					if (!texture.from && (std::string_view(texture.slot) == "diffuse" || std::string_view(texture.slot) == "base")) {
						texture.path = object.lodTexture;
						texture.from = "convention";
					}
			if (object.category == Category::kTreeLOD && a_shape.textures.empty())
				a_shape.textures.push_back({ .slot = "base", .path = object.lodTexture, .from = "convention" });
			if (auto* actor = object.ref ? object.ref->As<RE::Actor>() : nullptr)
				ReadActorPart(actor, a_shape);
		}

		void ReadObject(Object& a_object)
		{
			const auto* base = a_object.ref ? a_object.ref->GetBaseObject() : nullptr;
			if (base)
				a_object.mesh = ModelOf(base);
			AddPlugins(a_object.plugins, a_object.ref.get(), "ref");
			AddPlugins(a_object.plugins, base, "base");
			AddPlugins(a_object.plugins, a_object.water, "water");
			if (a_object.cell)
				AddPlugins(a_object.plugins, RE::TESForm::LookupByID(a_object.cell), "cell");
			for (auto* land : a_object.landTextures) {
				if (!land)
					continue;
				AddPlugins(a_object.plugins, land, "land");
				AddPlugins(a_object.plugins, land->textureSet, "textureSet");
				for (const auto* plant : land->textureGrassList)
					AddPlugins(a_object.plugins, plant, "grass");
			}
		}

		void DescribeObject(Object& a_object)
		{
			json out{ { "category", Name(a_object.category) } };
			if (a_object.ref) {
				out["ref"] = IdentifyWithPlugins(a_object.ref.get());
				out["base"] = IdentifyWithPlugins(a_object.ref->GetBaseObject());
			} else {
				out["ref"] = nullptr;
				out["base"] = nullptr;
				out["node"] = a_object.node;
			}
			out["mesh"] = PathJson(a_object.mesh);
			if (a_object.category == Category::kWater)
				out["water"] = IdentifyWithPlugins(a_object.water);
			if (a_object.category == Category::kLand) {
				out["cell"] = IdentifyWithPlugins(RE::TESForm::LookupByID(a_object.cell));
				out["landTextures"] = json::array();
				for (auto* land : a_object.landTextures)
					out["landTextures"].push_back(LandTextureJson(land));
			}
			a_object.details = std::move(out);
		}

		json TextureJson(const Texture& a_texture)
		{
			json out{
				{ "slot", a_texture.slot },
				{ "path", a_texture.path.empty() ? json(nullptr) : json(a_texture.path) },
				{ "from", a_texture.from ? json(a_texture.from) : json(nullptr) },
				{ "loaded", a_texture.loaded },
			};
			if (!a_texture.setPath.empty())
				out["setPath"] = a_texture.setPath;
			return out;
		}

		json DescribeShape(const Scene& a_scene, std::uint32_t a_index)
		{
			const auto& shape = a_scene.shapes[a_index];
			const auto& count = a_scene.picture->Shapes()[a_index];
			const auto  total = a_scene.picture->SampleCount();
			auto*       geometry = shape.snapshot.geometry.get();
			auto*       shader = geometry->GetGeometryRuntimeData().shaderProperty.get();
			auto*       material = shader && netimmerse_cast<RE::BSLightingShaderProperty*>(shader) ? shader->GetBaseMaterial() : nullptr;
			json        out{
				{ "node", TextOf(geometry->name.c_str()) },
				{ "shader", shader ? json(ShaderName(shader)) : json(nullptr) },
				{ "feature", material ? json(FeatureName(material->GetFeature())) : json(nullptr) },
				{ "state", a_scene.objects[shape.object].category == Category::kSky ? "sky" : ViewAssetsLogic::State(count, shape.drawn) },
				{ "share", ViewAssetsLogic::Share(count.visible, total) },
				{ "behindSeeThrough", ViewAssetsLogic::Share(count.behindSeeThrough, total) },
				{ "solid", shape.layer == Layer::kSolid },
				{ "textureSet", shader ? IdentifyWithPlugins(RecordOf(shader)) : json(nullptr) },
				{ "textures", json::array() },
			};
			if (shape.undrawn)
				out["whyUnknown"] = shape.undrawn;
			for (const auto& texture : shape.textures)
				out["textures"].push_back(TextureJson(texture));
			if (!shape.part.is_null()) {
				out["part"] = shape.part;
				out["part"]["mesh"] = PathJson(shape.mesh);
			}
			return out;
		}

		void OnMainThread(const std::shared_ptr<Scene>& a_scene, std::size_t a_count, const std::function<void(Scene&, std::size_t)>& a_step)
		{
			for (std::size_t next = 0; next < a_count;) {
				next = MainThread::RunAndWait([a_scene, a_count, a_step, next]() -> json {
					const auto  start = Clock::now();
					std::size_t i = next;
					while (i < a_count) {
						a_step(*a_scene, i++);
						if (Clock::now() - start > kStepTime)
							break;
					}
					return i;
				}).get<std::size_t>();
			}
		}

		std::string_view StateOf(const Scene& a_scene, std::uint32_t a_object)
		{
			const auto& object = a_scene.objects[a_object];
			const auto& count = a_scene.picture->Objects()[a_object];
			if (object.category == Category::kSky)
				return "sky";
			const auto drawn = std::ranges::count_if(object.shapes, [&](std::uint32_t a_shape) { return a_scene.shapes[a_shape].drawn; });
			const bool known = static_cast<std::size_t>(drawn) == object.shapes.size() || (drawn > 0 && count.visible > 0);
			return ViewAssetsLogic::State(count, known);
		}

		json ObjectJson(const Scene& a_scene, std::uint32_t a_object)
		{
			const auto& object = a_scene.objects[a_object];
			const auto& count = a_scene.picture->Objects()[a_object];
			const auto  total = a_scene.picture->SampleCount();
			auto        screen = count.screen;
			Join(screen, object.screen);
			json out = object.details;
			out["state"] = StateOf(a_scene, a_object);
			out["share"] = ViewAssetsLogic::Share(count.visible, total);
			out["drawnShare"] = ViewAssetsLogic::Share(count.drawn, total);
			out["behindSeeThrough"] = ViewAssetsLogic::Share(count.behindSeeThrough, total);
			out["screen"] = ViewAssetsLogic::ScreenJson(screen);
			return out;
		}

		json NotCovered(const Scene& a_scene)
		{
			json       out = json::array();
			const auto add = [&](const char* a_what, const char* a_why, std::size_t a_count) {
				if (a_count > 0)
					out.push_back({ { "what", a_what }, { "why", a_why }, { "shapes", a_count } });
			};
			const auto count = [&](auto&& a_test) { return static_cast<std::size_t>(std::ranges::count_if(a_scene.shapes, a_test)); };
			add("grass and distant trees", "drawn as many copies whose places are only on the graphics card: listed with a rectangle, no share",
				count([](const Shape& s) { return s.undrawn && std::string_view(s.undrawn) == "instanced"; }));
			add("other shapes without triangles to read", "particles, and meshes whose data only the graphics card holds: listed with a rectangle, no share",
				count([](const Shape& s) { return s.undrawn && s.undrawn != kOutOfTime && std::string_view(s.undrawn) != "instanced" && std::string_view(s.undrawn) != "sky"; }));
			add("shapes not reached", "the time for the picture ran out: listed with a rectangle, no share",
				count([](const Shape& s) { return s.undrawn == kOutOfTime; }));
			if (a_scene.firstPerson)
				out.push_back({ { "what", "first-person arms and weapon" }, { "why", "drawn with a camera of their own" }, { "shapes", nullptr } });
			out.push_back({ { "what", "menus, HUD, screen effects and what a plugin draws itself" }, { "why", "not in the scene graph" }, { "shapes", nullptr } });
			return out;
		}

		void LocateFiles(json& a_files, Clock::time_point a_start, bool a_wanted, std::vector<std::string>& a_truncatedBy)
		{
			for (auto& file : a_files) {
				file["file"] = nullptr;
				if (!a_wanted)
					continue;
				if (Clock::now() - a_start > kFilesTime) {
					if (std::ranges::find(a_truncatedBy, "filesTime") == a_truncatedBy.end())
						a_truncatedBy.push_back("filesTime");
					continue;
				}
				file["file"] = AssetFiles::Locate(file["path"].get<std::string>());
			}
		}

		json Report(const std::shared_ptr<Scene>& a_scene, const ViewAssetsLogic::Request& a_request)
		{
			auto&       scene = *a_scene;
			const auto& picture = *scene.picture;
			const auto  total = picture.SampleCount();

			std::vector<std::uint32_t> shown;  // objects seen or not known to be hidden, largest first
			std::vector<std::uint32_t> unseen;
			json                       counts{ { "objects", scene.objects.size() }, { "shapes", scene.shapes.size() } };
			for (const char* state : { "visible", "partly", "hidden", "tooSmall", "outside", "sky", "unknown" })
				counts[state] = 0;
			for (std::uint32_t i = 0; i < scene.objects.size(); ++i) {
				const auto state = std::string(StateOf(scene, i));
				counts[state] = counts[state].get<std::size_t>() + 1;
				if (state != "outside")
					(state == "hidden" || state == "tooSmall" ? unseen : shown).push_back(i);
			}
			counts["fadedOut"] = scene.faded;
			counts["switchedOff"] = scene.switchedOff;
			counts["withoutShader"] = scene.withoutShader;
			const auto larger = [&](std::uint32_t a, std::uint32_t b) {
				return picture.Objects()[a].visible != picture.Objects()[b].visible ? picture.Objects()[a].visible > picture.Objects()[b].visible :
				                                                                      picture.Objects()[a].drawn > picture.Objects()[b].drawn;
			};
			std::ranges::stable_sort(shown, larger);
			std::ranges::stable_sort(unseen, larger);

			auto listed = shown;
			if (a_request.includeHidden)
				listed.insert(listed.end(), unseen.begin(), unseen.end());
			const auto matched = listed.size();
			if (listed.size() > a_request.limit)
				listed.resize(a_request.limit);

			std::vector<bool> isListed(scene.objects.size(), false);
			for (const auto index : listed)
				isListed[index] = true;
			const auto                 counted = [&](std::uint32_t a_shape) { return !scene.shapes[a_shape].drawn || picture.Shapes()[a_shape].visible > 0; };
			std::vector<std::uint32_t> wanted;
			for (std::uint32_t i = 0; i < scene.shapes.size(); ++i)
				if (counted(i) || isListed[scene.shapes[i].object])
					wanted.push_back(i);
			OnMainThread(a_scene, scene.objects.size(), [](Scene& s, std::size_t i) { ReadObject(s.objects[i]); });
			OnMainThread(a_scene, wanted.size(), [wanted](Scene& s, std::size_t i) { ReadShape(s, s.shapes[wanted[i]]); });

			std::vector<std::pair<std::uint32_t, std::uint32_t>> rows;
			for (const auto index : listed) {
				rows.emplace_back(index, kNone);
				for (const auto shape : scene.objects[index].shapes)
					if (counted(shape) || (a_request.includeHidden && ViewAssetsLogic::State(picture.Shapes()[shape], true) != "outside"))
						rows.emplace_back(index, shape);
			}
			OnMainThread(a_scene, rows.size(), [rows](Scene& s, std::size_t i) {
				const auto [index, shape] = rows[i];
				auto& object = s.objects[index];
				if (shape == kNone) {
					DescribeObject(object);
					object.details["shapes"] = json::array();
				} else {
					object.details["shapes"].push_back(DescribeShape(s, shape));
				}
			});

			Tally meshes;
			Tally textures;
			Tally plugins;
			for (const auto& [plugin, use] : scene.plugins)
				plugins.Add(plugin, 0, std::nullopt, use);
			for (const auto index : shown) {
				const auto& object = scene.objects[index];
				const auto  samples = picture.Objects()[index].visible;
				meshes.Add(object.mesh, samples, index);
				for (auto it = object.plugins.begin(); it != object.plugins.end(); ++it) {
					const bool again = std::ranges::contains(object.plugins.begin(), it, it->plugin, &PluginUse::plugin);
					plugins.Add(it->plugin, again ? 0 : samples, index, it->use);
				}
				for (const auto shape : object.shapes) {
					if (!counted(shape))
						continue;
					const auto visible = picture.Shapes()[shape].visible;
					meshes.Add(scene.shapes[shape].mesh, visible, index);
					meshes.Add(scene.shapes[shape].headFile, visible, index);
					for (const auto& [plugin, use] : scene.shapes[shape].plugins)
						plugins.Add(plugin, std::ranges::contains(object.plugins, plugin, &PluginUse::plugin) ? 0 : visible, index, use, shape);
					for (const auto& texture : scene.shapes[shape].textures)
						textures.Add(texture.path, visible, index, texture.slot, shape);
				}
			}

			json objects = json::array();
			for (const auto index : listed)
				objects.push_back(ObjectJson(scene, index));
			const auto start = Clock::now();
			json       meshList = ViewAssetsLogic::ToJson(meshes.Largest(a_request.limit), total, "path");
			json       textureList = ViewAssetsLogic::ToJson(textures.Largest(a_request.limit), total, "path", "slots");
			LocateFiles(meshList, start, a_request.files, scene.truncatedBy);
			LocateFiles(textureList, start, a_request.files, scene.truncatedBy);

			auto sky = scene.sky.is_null() ? json::object() : scene.sky;
			sky["share"] = ViewAssetsLogic::Share(static_cast<std::uint32_t>(total) - picture.SolidSamples(), total);

			json out{
				{ "schema", ViewAssetsLogic::kSchema },
				{ "vr", REL::Module::IsVR() },
				{ "picture", { { "width", picture.Width() }, { "height", picture.Height() } } },
				{ "counts", std::move(counts) },
				{ "sky", std::move(sky) },
				{ "cell", scene.cell },
				{ "matched", matched },
				{ "returned", objects.size() },
				{ "truncated", matched > objects.size() },
				{ "objects", std::move(objects) },
				{ "meshes", { { "total", meshes.Size() }, { "truncated", meshes.Size() > meshList.size() }, { "items", std::move(meshList) } } },
				{ "textures", { { "total", textures.Size() }, { "truncated", textures.Size() > textureList.size() }, { "items", std::move(textureList) } } },
			};
			auto pluginList = ViewAssetsLogic::ToJson(plugins.Largest(a_request.limit), total, "name", "uses");
			out["plugins"] = json{ { "total", plugins.Size() }, { "truncated", plugins.Size() > pluginList.size() }, { "items", std::move(pluginList) } };
			out["coverage"] = json{
				{ "complete", scene.truncatedBy.empty() },
				{ "truncatedBy", scene.truncatedBy },
				{ "nodesVisited", scene.nodes },
				{ "notCovered", NotCovered(scene) },
				{ "reliability", kReliability },
			};
			return out;
		}

		class Release
		{
		public:
			explicit Release(std::shared_ptr<Scene>& a_scene) :
				m_scene(a_scene) {}
			Release(const Release&) = delete;
			Release& operator=(const Release&) = delete;
			~Release()
			{
				MainThread::Post([scene = std::move(m_scene)]() mutable { scene.reset(); });
			}

		private:
			std::shared_ptr<Scene>& m_scene;
		};
	}

	ScreenBounds::WorldToCam WorldCamera()
	{
		const auto* camera = RE::Main::WorldRootCamera();
		if (!camera)
			throw ToolError(503, "no world camera (no loaded world?)");
		return std::bit_cast<ScreenBounds::WorldToCam>(REL::Module::IsVR() ? camera->GetVRRuntimeData().worldToCam : camera->GetRuntimeData().worldToCam);
	}

	json Handle(const json& a_args)
	{
		std::string error;
		const auto  request = ViewAssetsLogic::Parse(a_args, error);
		if (!request)
			throw ToolError(400, error);
		auto          scene = std::make_shared<Scene>();
		const Release release(scene);
		MainThread::RunAndWait([scene]() -> json { ReadScene(*scene); return nullptr; });
		TakePicture(*scene);
		auto out = Report(scene, *request);
		try {
			OnMainThread(scene, scene->shapes.size(), [](Scene& s, std::size_t i) { s.shapes[i] = {}; });
		} catch (const ToolError&) {
		}
		return out;
	}
}
