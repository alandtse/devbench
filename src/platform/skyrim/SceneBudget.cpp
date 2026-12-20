#include "SceneBudget.h"

#include <cstring>

namespace dvb::SceneBudget
{
	namespace
	{
		using SceneBudgetLogic::Counts;
		using SceneBudgetLogic::Slot;

		const REL::VariantID kEstimateCollisionShapeComplexity{ 15429, 15599, 0x1d3f40 };

		constexpr std::size_t   kUserDataOffsetFlat = 0x0F8;
		constexpr std::size_t   kUserDataOffsetVR = 0x110;
		constexpr std::uint64_t kVertexDescStrideMask = 0xF;
		constexpr std::uint64_t kVertexDescStrideUnit = 4;
		constexpr std::size_t   kMaxNodesGuard = 2'000'000;

		std::uint64_t& At(Counts& a_counts, Slot a_slot) { return a_counts[static_cast<std::size_t>(a_slot)]; }

		bool IsEngineSkippedMarker(const RE::NiAVObject* a_object)
		{
			const char* name = a_object->name.c_str();
			if (!name)
				return false;
			const std::string_view view(name);
			return view.starts_with("FurnitureMarker") || view.starts_with("AnimInteractionMarker");
		}

		RE::TESObjectREFR* OwnUserDataWithoutParentFallback(RE::NiAVObject* a_object)
		{
			return REL::RelocateMember<RE::TESObjectREFR*>(a_object, kUserDataOffsetFlat, kUserDataOffsetVR);
		}

		const RE::hkpShape* OwnCollisionShape(RE::NiAVObject* a_object)
		{
			auto* collision = a_object->collisionObject.get();
			auto* bhk = collision ? netimmerse_cast<RE::bhkNiCollisionObject*>(collision) : nullptr;
			auto* body = bhk ? bhk->body.get() : nullptr;
			auto* world = body ? static_cast<RE::hkpWorldObject*>(body->referencedObject.get()) : nullptr;
			return world ? world->GetShape() : nullptr;
		}

		std::uint32_t CollisionCost(const RE::hkpShape* a_shape)
		{
			using Fn = std::uint32_t(const RE::hkpShape*);
			static REL::Relocation<Fn> fn{ kEstimateCollisionShapeComplexity };
			return fn(a_shape);
		}

		bool IsActorBase(const RE::TESBoundObject* a_base)
		{
			const auto type = a_base ? a_base->GetFormType() : RE::FormType::None;
			return type == RE::FormType::NPC || type == RE::FormType::LeveledNPC;
		}

		bool HasControllersInSubtree(RE::NiAVObject* a_root)
		{
			std::vector<RE::NiAVObject*> stack{ a_root };
			std::size_t                  seen = 0;
			while (!stack.empty() && seen++ < kMaxNodesGuard) {
				auto* object = stack.back();
				stack.pop_back();
				if (!object)
					continue;
				if (object->GetControllers())
					return true;
				if (auto* node = object->AsNode()) {
					auto& children = node->GetChildren();
					for (auto i = children.free_idx(); i > 0; --i)
						if (const auto& child = children[i - 1])
							stack.push_back(child.get());
				}
			}
			return false;
		}

		bool CountReferenceRootStopsDescent(RE::NiAVObject* a_object, bool a_isWalkRoot, Counts& a_counts, Traversal& a_traversal)
		{
			auto* ref = a_object->AsFadeNode() ? OwnUserDataWithoutParentFallback(a_object) : nullptr;
			if (!ref)
				return false;
			auto* base = ref->GetBaseObject();
			if (base && base->IsMarker())
				return false;
			++At(a_counts, Slot::kRefs);
			if (HasControllersInSubtree(a_object)) {
				++At(a_counts, Slot::kActiveRefs);
				if (base && a_traversal.animatedBases.insert(base->GetFormID()).second)
					++At(a_counts, Slot::kAnimatedObjects);
			}
			if (IsActorBase(base))
				++At(a_counts, Slot::kActorRefs);
			if (const auto* shape = OwnCollisionShape(a_object))
				At(a_counts, Slot::kHavokTriCost) += CollisionCost(shape);
			return !a_isWalkRoot && IsActorBase(base);
		}

		void CountGeometry(RE::BSGeometry* a_geometry, RE::NiNode* a_parent, Counts& a_counts)
		{
			++At(a_counts, Slot::kGeometry);
			if (auto* particles = netimmerse_cast<RE::NiParticleSystem*>(a_geometry)) {
				++At(a_counts, Slot::kEmitters);
				if (auto* data = particles->GetParticlesRuntimeData().particleData.get())
					At(a_counts, Slot::kParticles) += data->GetParticlesRuntimeData().maxNumVertices;
			}
			if (auto* tri = a_geometry->AsTriShape()) {
				const auto& triData = tri->GetTrishapeRuntimeData();
				At(a_counts, Slot::kTriangles) += triData.triangleCount;
				std::uint64_t desc = 0;
				std::memcpy(&desc, &a_geometry->GetGeometryRuntimeData().vertexDesc, sizeof(desc));
				At(a_counts, Slot::kGeometryMemory) += (desc & kVertexDescStrideMask) * kVertexDescStrideUnit * triData.vertexCount;
			}
			const bool underDecalNode = a_parent && netimmerse_cast<RE::BGSDecalNode*>(a_parent);
			bool       decalShader = false;
			if (auto* shader = a_geometry->GetGeometryRuntimeData().shaderProperty.get())
				decalShader = shader->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kDecal, RE::BSShaderProperty::EShaderPropertyFlag::kDynamicDecal);
			if (underDecalNode || decalShader)
				++At(a_counts, Slot::kDecals);
		}
	}

	Counts Walk(RE::NiAVObject* a_root, const IsActiveLight& a_isActiveLight, Traversal& a_traversal)
	{
		Counts counts{};
		if (!a_root)
			return counts;

		struct Entry
		{
			RE::NiAVObject* object;
			RE::NiNode*     parent;
		};
		std::vector<Entry> stack{ { a_root, nullptr } };
		while (!stack.empty() && a_traversal.visited < kMaxNodesGuard) {
			const auto [object, parent] = stack.back();
			stack.pop_back();
			if (!object || IsEngineSkippedMarker(object))
				continue;
			++a_traversal.visited;

			if (auto* light = netimmerse_cast<RE::NiLight*>(object); light && a_isActiveLight(light))
				++At(counts, Slot::kLights);
			if (CountReferenceRootStopsDescent(object, object == a_root, counts, a_traversal))
				continue;

			if (auto* node = object->AsNode()) {
				// free_idx(), not size(): size() skips null slots, so indexing up to it misses the children after one.
				auto& children = node->GetChildren();
				for (auto i = children.free_idx(); i > 0; --i)
					if (const auto& child = children[i - 1])
						stack.push_back({ child.get(), node });
			} else if (auto* geometry = object->AsGeometry()) {
				CountGeometry(geometry, parent, counts);
			}
		}
		if (!stack.empty())
			a_traversal.complete = false;
		return counts;
	}

	namespace
	{
		RE::Setting* FindSetting(const std::string& a_name)
		{
			auto* ini = a_name.empty() ? nullptr : RE::INISettingCollection::GetSingleton();
			return ini ? ini->GetSetting(a_name) : nullptr;
		}
	}

	SceneBudgetLogic::Limits ReadLimits(bool a_interior)
	{
		SceneBudgetLogic::Limits limits{};
		for (std::size_t i = 0; i < SceneBudgetLogic::kSlotCount; ++i) {
			const auto slot = static_cast<Slot>(i);
			if (auto* cap = FindSetting(SceneBudgetLogic::CapSetting(slot, a_interior)))
				limits[i].cap = cap->GetUnsignedInteger();
			if (auto* cost = FindSetting(SceneBudgetLogic::MsCostSetting(slot)))
				limits[i].msEach = SceneBudgetLogic::FloatAsDecimal(cost->GetFloat());
		}
		return limits;
	}

	std::optional<double> ReadMaxMs()
	{
		if (auto* max = FindSetting(std::string(SceneBudgetLogic::kMaxMsSetting)))
			return SceneBudgetLogic::FloatAsDecimal(max->GetFloat());
		return std::nullopt;
	}
}
