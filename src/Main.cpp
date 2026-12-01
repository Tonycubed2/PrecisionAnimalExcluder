// Precision Animal Excluder 1.6.0
// Built against CommonLibSSE-NG 6.7.0 for Skyrim AE 1.6.1170 and 1.7.99.
//
// What it does:
//   - Animals and creatures (ActorTypeAnimal / ActorTypeCreature on their race
//     or base NPC, plus Mihail creature NPCs whose EditorID contains "mihail")
//     are NEVER in Precision. The exclusion is re-applied every 250 ms,
//     because Precision wipes its exclusion list whenever the physics world
//     changes (doors, cells, loads).
//   - Precision switches off the game's normal melee hit detection for every
//     attacker it handles, so nobody could hurt an excluded animal. This plugin
//     sits in front of those two Precision hooks (in memory only; Precision's
//     files are not changed): when a swing's normal hit target is an animal,
//     the normal hit goes through. Every other swing goes to Precision as before.
//   - To see the game's original code before Precision changes it, this DLL must
//     load BEFORE Precision.dll. It is named 00_PrecisionAnimalExcluder.dll for
//     that. If it loads after Precision anyway, it logs an error and leaves
//     animals in Precision so they can still be hit.
//   - Pre-hit safety net: ignores a Precision hit when both the attacker and
//     the target are animals or creatures.
//   - The player is never treated as an animal (werewolf / vampire lord races
//     carry creature keywords).
//
// Log: Documents\My Games\Skyrim Special Edition\SKSE\PrecisionAnimalExcluder.log

#include "PrecisionAPI.h"

#include <chrono>
#include <thread>
#include <unordered_set>

SKSEPluginInfo(
	.Version = REL::Version{ 1, 6, 0, 0 },
	.Name = "PrecisionAnimalExcluder"sv,
	.Author = "CageTV"sv,
	.StructCompatibility = SKSE::StructCompatibility::Independent,
	.RuntimeCompatibility = SKSE::VersionIndependence::AddressLibrary)

namespace
{
	// Skyrim.esm keyword FormIDs
	constexpr RE::FormID kActorTypeAnimalID = 0x00013798;
	constexpr RE::FormID kActorTypeCreatureID = 0x00013795;

	// How often the exclusion is re-applied
	constexpr auto kTickInterval = std::chrono::milliseconds(250);

	PRECISION_API::IVPrecision4* g_precision = nullptr;
	bool                         g_callbackAdded = false;

	RE::BGSKeyword* g_keywordAnimal = nullptr;
	RE::BGSKeyword* g_keywordCreature = nullptr;

	// Main-thread-only state: animals excluded since the last game load
	std::unordered_set<RE::FormID> g_seen;

	std::atomic<bool>          g_tickQueued{ false };
	std::atomic<std::uint32_t> g_ignoredHitCount{ 0 };
	std::atomic<std::uint32_t> g_vanillaHitCount{ 0 };

	// Precision's two melee hooks (AttackHooks::Func1 / Func2 in its Hooks.h):
	// call sites inside the game's melee hit function, ID 37650 (SE) / 38603 (AE).
	// Same offsets on 1.6.1170 and 1.7.99.
	using MeleeTargetActor_t = RE::Actor*(RE::Actor*);
	using MeleeTargetRef_t = RE::TESObjectREFR*(RE::Actor*);

	std::uintptr_t g_site1 = 0;
	std::uintptr_t g_site2 = 0;
	std::uintptr_t g_vanilla1 = 0;  // game's original functions
	std::uintptr_t g_vanilla2 = 0;
	std::uintptr_t g_previous1 = 0;  // whatever was installed before us (Precision)
	std::uintptr_t g_previous2 = 0;
	bool           g_vanillaCaptured = false;
	bool           g_hooksInstalled = false;

	RE::BGSKeyword* ResolveKeyword(RE::FormID a_id, std::string_view a_editorID)
	{
		if (auto* form = RE::TESForm::LookupByID(a_id)) {
			if (auto* keyword = form->As<RE::BGSKeyword>()) {
				return keyword;
			}
		}
		return RE::TESForm::LookupByEditorID<RE::BGSKeyword>(a_editorID);
	}

	void ResolveKeywords()
	{
		g_keywordAnimal = ResolveKeyword(kActorTypeAnimalID, "ActorTypeAnimal"sv);
		g_keywordCreature = ResolveKeyword(kActorTypeCreatureID, "ActorTypeCreature"sv);

		logger::info("Keyword ActorTypeAnimal: {}", g_keywordAnimal ? "found" : "NOT FOUND");
		logger::info("Keyword ActorTypeCreature: {}", g_keywordCreature ? "found" : "NOT FOUND");
	}

	bool ContainsMihail(std::string_view a_editorID)
	{
		constexpr std::string_view needle = "mihail"sv;

		if (a_editorID.size() < needle.size()) {
			return false;
		}

		for (std::size_t i = 0; i + needle.size() <= a_editorID.size(); ++i) {
			bool match = true;

			for (std::size_t j = 0; j < needle.size(); ++j) {
				char c = a_editorID[i + j];

				if (c >= 'A' && c <= 'Z') {
					c = static_cast<char>(c + ('a' - 'A'));
				}

				if (c != needle[j]) {
					match = false;
					break;
				}
			}

			if (match) {
				return true;
			}
		}

		return false;
	}

	bool HasExcludedKeyword(const RE::BGSKeywordForm* a_form)
	{
		if (!a_form) {
			return false;
		}

		if (g_keywordAnimal && a_form->HasKeyword(g_keywordAnimal)) {
			return true;
		}

		if (g_keywordCreature && a_form->HasKeyword(g_keywordCreature)) {
			return true;
		}

		return false;
	}

	bool IsAnimalOrCreature(RE::Actor* a_actor)
	{
		if (!a_actor) {
			return false;
		}

		if (a_actor == RE::PlayerCharacter::GetSingleton()) {
			return false;
		}

		auto* base = a_actor->GetActorBase();

		// Mihail creature mods often use NPC_ records without the standard
		// keywords. Their EditorIDs contain "mihail" (needs po3 Tweaks, which
		// keeps EditorIDs in memory).
		if (base) {
			if (const char* editorID = base->GetFormEditorID(); editorID && *editorID) {
				if (ContainsMihail(editorID)) {
					return true;
				}
			}
		}

		if (auto* race = a_actor->GetRace(); race && HasExcludedKeyword(race)) {
			return true;
		}

		if (base) {
			if (base->race && HasExcludedKeyword(base->race)) {
				return true;
			}

			if (HasExcludedKeyword(base)) {
				return true;
			}
		}

		return false;
	}

	bool IsInGameCode(std::uintptr_t a_address)
	{
		const auto text = REL::Module::get().segment(REL::Segment::textx);
		return a_address >= text.address() && a_address < text.address() + text.size();
	}

	bool ReadCallTarget(std::uintptr_t a_site, std::uintptr_t& a_target)
	{
		const auto* bytes = reinterpret_cast<const std::uint8_t*>(a_site);
		if (bytes[0] != 0xE8) {
			return false;
		}
		const auto disp = *reinterpret_cast<const std::int32_t*>(a_site + 1);
		a_target = a_site + 5 + static_cast<std::intptr_t>(disp);
		return true;
	}

	// Runs in SKSEPlugin_Load, before Precision.dll loads and patches these spots.
	void CaptureVanillaTargets()
	{
		REL::Relocation<std::uintptr_t> meleeHit{ RELOCATION_ID(37650, 38603) };
		const bool ae = REL::Module::IsAE();
		g_site1 = meleeHit.address() + (ae ? 0x2CA : 0x2C1);
		g_site2 = meleeHit.address() + (ae ? 0x2E6 : 0x2DD);

		std::uintptr_t t1 = 0;
		std::uintptr_t t2 = 0;
		const bool ok1 = ReadCallTarget(g_site1, t1);
		const bool ok2 = ReadCallTarget(g_site2, t2);

		if (!ok1 || !ok2) {
			logger::error("Melee hook spots do not contain call instructions; unknown game build. Animals will NOT be excluded.");
			return;
		}

		if (!IsInGameCode(t1) || !IsInGameCode(t2)) {
			logger::error("Precision.dll (or another mod) patched the melee hit code before this plugin loaded. "
						  "Make sure the file is named 00_PrecisionAnimalExcluder.dll so it loads before Precision.dll. "
						  "Animals will NOT be excluded (so they can still be hit).");
			return;
		}

		g_vanilla1 = t1;
		g_vanilla2 = t2;
		g_vanillaCaptured = true;
		logger::info("Captured the game's original melee hit code (loaded before Precision)");
	}

	RE::Actor* Hook_MeleeTargetActor(RE::Actor* a_attacker)
	{
		auto* result = reinterpret_cast<MeleeTargetActor_t*>(g_previous1)(a_attacker);
		if (result || !a_attacker || !g_precision) {
			return result;
		}

		// Precision only blanks the target for attackers it is handling.
		if (!g_precision->IsActorActive(a_attacker->GetHandle())) {
			return result;
		}

		auto* vanilla = reinterpret_cast<MeleeTargetActor_t*>(g_vanilla1)(a_attacker);
		if (vanilla && IsAnimalOrCreature(vanilla)) {
			g_vanillaHitCount.fetch_add(1, std::memory_order_relaxed);
			return vanilla;
		}

		return nullptr;
	}

	RE::TESObjectREFR* Hook_MeleeTargetRef(RE::Actor* a_attacker)
	{
		auto* result = reinterpret_cast<MeleeTargetRef_t*>(g_previous2)(a_attacker);
		if (result || !a_attacker || !g_precision) {
			return result;
		}

		if (!g_precision->IsActorActive(a_attacker->GetHandle())) {
			return result;
		}

		auto* vanilla = reinterpret_cast<MeleeTargetRef_t*>(g_vanilla2)(a_attacker);
		if (vanilla) {
			if (auto* actor = vanilla->As<RE::Actor>(); actor && IsAnimalOrCreature(actor)) {
				return vanilla;
			}
		}

		return nullptr;
	}

	// Runs at PostLoad, after Precision has installed its hooks.
	void InstallHooks()
	{
		if (!g_vanillaCaptured) {
			return;
		}

		std::uintptr_t now1 = 0;
		std::uintptr_t now2 = 0;
		if (!ReadCallTarget(g_site1, now1) || !ReadCallTarget(g_site2, now2)) {
			logger::error("Melee hook spots changed unexpectedly. Animals will NOT be excluded.");
			return;
		}

		if (now1 == g_vanilla1 && now2 == g_vanilla2) {
			logger::error("Precision did not hook the melee hit code (is Precision.dll installed?). Animals will NOT be excluded.");
			return;
		}

		auto& trampoline = SKSE::GetTrampoline();
		g_previous1 = trampoline.write_call<5>(g_site1, Hook_MeleeTargetActor);
		g_previous2 = trampoline.write_call<5>(g_site2, Hook_MeleeTargetRef);

		g_hooksInstalled = true;
		logger::info("Melee hooks installed in front of Precision: normal hits are allowed against animals");
	}

	void Exclude(RE::Actor* a_actor)
	{
		// Never exclude unless the melee hooks are in place, or nobody could hit animals.
		if (!g_hooksInstalled || !g_precision || !a_actor) {
			return;
		}

		if (IsAnimalOrCreature(a_actor)) {
			g_precision->ToggleDisableActor(a_actor->GetHandle(), true);
			g_seen.insert(a_actor->GetFormID());
		}
	}

	// Runs on the main thread every 250 ms.
	void Tick()
	{
		g_tickQueued.store(false);

		if (!g_precision) {
			return;
		}

		auto* player = RE::PlayerCharacter::GetSingleton();
		if (!player || !player->GetParentCell()) {
			return;
		}

		auto* processLists = RE::ProcessLists::GetSingleton();
		if (!processLists) {
			return;
		}

		processLists->ForEachHighActor([](RE::Actor* a_actor) {
			Exclude(a_actor);
			return RE::BSContainer::ForEachResult::kContinue;
		});
	}

	void StartTicker()
	{
		static std::atomic<bool> started{ false };
		if (started.exchange(true)) {
			return;
		}

		std::thread([]() {
			for (;;) {
				std::this_thread::sleep_for(kTickInterval);

				// Only one tick waiting at a time, so nothing piles up during loading screens.
				if (g_tickQueued.exchange(true)) {
					continue;
				}

				if (auto* tasks = SKSE::GetTaskInterface()) {
					tasks->AddTask([]() { Tick(); });
				} else {
					g_tickQueued.store(false);
				}
			}
		}).detach();

		logger::info("Exclusion re-check started (every {} ms)", kTickInterval.count());
	}

	PRECISION_API::PreHitCallbackReturn OnPreHit(const PRECISION_API::PrecisionHitData& a_hitData)
	{
		PRECISION_API::PreHitCallbackReturn result{};

		auto* attacker = a_hitData.attacker;
		auto* target = a_hitData.target ? a_hitData.target->As<RE::Actor>() : nullptr;

		// Animals are never in Precision, so this should never trigger. It is a
		// last-resort guard against animal-vs-animal Precision hits.
		if (attacker && target && IsAnimalOrCreature(attacker) && IsAnimalOrCreature(target)) {
			result.bIgnoreHit = true;
			g_ignoredHitCount.fetch_add(1, std::memory_order_relaxed);
		}

		return result;
	}

	class ActorLoadEvent : public RE::BSTEventSink<RE::TESObjectLoadedEvent>
	{
	public:
		static ActorLoadEvent* GetSingleton()
		{
			static ActorLoadEvent singleton;
			return &singleton;
		}

		RE::BSEventNotifyControl ProcessEvent(
			const RE::TESObjectLoadedEvent*                a_event,
			RE::BSTEventSource<RE::TESObjectLoadedEvent>*) override
		{
			if (!a_event || !a_event->loaded) {
				return RE::BSEventNotifyControl::kContinue;
			}

			auto* form = RE::TESForm::LookupByID(a_event->formID);
			if (auto* actor = form ? form->As<RE::Actor>() : nullptr) {
				Exclude(actor);
			}

			return RE::BSEventNotifyControl::kContinue;
		}
	};

	bool AcquirePrecision()
	{
		if (g_precision) {
			return true;
		}

		g_precision = reinterpret_cast<PRECISION_API::IVPrecision4*>(
			PRECISION_API::RequestPluginAPI(PRECISION_API::InterfaceVersion::V4));

		if (!g_precision) {
			return false;
		}

		logger::info("Precision API V4 acquired");

		if (!g_callbackAdded) {
			const auto result = g_precision->AddPreHitCallback(SKSE::GetPluginHandle(), OnPreHit);
			if (result == PRECISION_API::APIResult::OK || result == PRECISION_API::APIResult::AlreadyRegistered) {
				g_callbackAdded = true;
				logger::info("Pre-hit callback registered");
			} else {
				logger::warn("Pre-hit callback registration failed ({})", static_cast<int>(result));
			}
		}

		return true;
	}

	void OnGameStart(const char* a_reason)
	{
		logger::info("{}: {} animal(s)/creature(s) excluded since last load; normal hits let through on animals: {}; animal-vs-animal hits ignored: {}",
			a_reason, g_seen.size(), g_vanillaHitCount.load(std::memory_order_relaxed), g_ignoredHitCount.load(std::memory_order_relaxed));

		g_seen.clear();

		if (auto* processLists = RE::ProcessLists::GetSingleton()) {
			processLists->ForEachHighActor([](RE::Actor* a_actor) {
				Exclude(a_actor);
				return RE::BSContainer::ForEachResult::kContinue;
			});
		}

		logger::info("{}: {} nearby animal(s)/creature(s) excluded", a_reason, g_seen.size());
	}

	void OnSKSEMessage(SKSE::MessagingInterface::Message* a_msg)
	{
		if (!a_msg) {
			return;
		}

		switch (a_msg->type) {
		case SKSE::MessagingInterface::kPostLoad:
			InstallHooks();
			break;

		case SKSE::MessagingInterface::kPostPostLoad:
			if (!AcquirePrecision()) {
				logger::info("Precision API not available yet at PostPostLoad, will retry at DataLoaded");
			}
			break;

		case SKSE::MessagingInterface::kDataLoaded:
			ResolveKeywords();

			if (!AcquirePrecision()) {
				logger::error("Precision API V4 not available. Is Precision.dll installed and loading? Plugin is inactive.");
				break;
			}

			if (auto* holder = RE::ScriptEventSourceHolder::GetSingleton()) {
				holder->AddEventSink<RE::TESObjectLoadedEvent>(ActorLoadEvent::GetSingleton());
				logger::info("Actor load event sink registered");
			} else {
				logger::error("ScriptEventSourceHolder not available");
			}

			StartTicker();
			break;

		case SKSE::MessagingInterface::kPostLoadGame:
			OnGameStart("Game loaded");
			break;

		case SKSE::MessagingInterface::kNewGame:
			OnGameStart("New game");
			break;

		default:
			break;
		}
	}
}

SKSEPluginLoad(const SKSE::LoadInterface* a_skse)
{
	SKSE::Init(a_skse);

	logger::info("Game runtime: {}", REL::Module::get().version().string());

	SKSE::AllocTrampoline(64);
	CaptureVanillaTargets();

	auto* messaging = SKSE::GetMessagingInterface();
	if (!messaging || !messaging->RegisterListener(OnSKSEMessage)) {
		logger::critical("Could not register SKSE messaging listener");
		return false;
	}

	logger::info("Loaded, waiting for Precision");
	return true;
}
