#include "gui.hpp"

//Include just the files needed for faster compilation
#include "Dumper-7_5.3.2-29314046+++UE5+Release-5.3-ChainedTogether/CppSDK/SDK/CoreUObject_structs.hpp"
#include "Dumper-7_5.3.2-29314046+++UE5+Release-5.3-ChainedTogether/CppSDK/SDK/CoreUObject_classes.hpp"
#include "Dumper-7_5.3.2-29314046+++UE5+Release-5.3-ChainedTogether/CppSDK/SDK/InputCore_structs.hpp"
#include "Dumper-7_5.3.2-29314046+++UE5+Release-5.3-ChainedTogether/CppSDK/SDK/Engine_classes.hpp"
#include "Dumper-7_5.3.2-29314046+++UE5+Release-5.3-ChainedTogether/CppSDK/UnrealContainers.hpp"
#include "Dumper-7_5.3.2-29314046+++UE5+Release-5.3-ChainedTogether/CppSDK/SDK/BP_Character_classes.hpp"
#include "Dumper-7_5.3.2-29314046+++UE5+Release-5.3-ChainedTogether/CppSDK/SDK/BP_NewChain_classes.hpp"
#include "Dumper-7_5.3.2-29314046+++UE5+Release-5.3-ChainedTogether/CppSDK/SDK/BP_Chain_classes.hpp"
#include "Dumper-7_5.3.2-29314046+++UE5+Release-5.3-ChainedTogether/CppSDK/SDK/CustomGI_classes.hpp"
#include "Dumper-7_5.3.2-29314046+++UE5+Release-5.3-ChainedTogether/CppSDK/SDK/GS_Game_classes.hpp"
#include "Dumper-7_5.3.2-29314046+++UE5+Release-5.3-ChainedTogether/CppSDK/SDK/Basic.hpp"

#include "gui/renderer.hpp"
#include "hooks/hooking.hpp"
#include "lua/bindings/imgui_window.hpp"
#include "lua_extensions/lua_manager_extension.hpp"
#include "lua_extensions/lua_module_ext.hpp"

#include <chrono>
#include <cstdio>
#include <codecvt>
#include <gui/widgets/imgui_hotkey.hpp>
#include <input/hotkey.hpp>
#include <input/is_key_pressed.hpp>
#include <lua/lua_manager.hpp>
#include <memory/gm_address.hpp>
#include <misc/cpp/imgui_stdlib.h>
//#include <polyhook2/PE/IatHook.hpp>

CRITICAL_SECTION g_mutex = {0};

#define Lock()                          \
	{                                   \
		EnterCriticalSection(&g_mutex); \
	}

#define Unlock()                        \
	{                                   \
		LeaveCriticalSection(&g_mutex); \
	}

constexpr auto M_PI = 3.14159265358979323846;

namespace big
{
	static SDK::ABP_Character_C* g_pawn                = nullptr;
	static SDK::APlayerController* g_player_controller = nullptr;
	static SDK::UCustomGI_C* g_customgi                = nullptr;
	static SDK::AHUD* g_ahud                           = nullptr;

	// ===== 游戏状态快照（游戏主线程写，渲染线程只读）=====
	// 渲染线程一律不再直接解引用 UE 对象指针（g_pawn 等由主线程独占写），
	// 只消费下面的 POD 快照，避免与游戏主线程并发读写导致的野指针崩溃
	// （联机时 Pawn/PlayerController 重建频繁，旧实现在渲染线程遍历游戏对象导致崩溃）。
	struct snap_line_t
	{
		SDK::FVector2D a, b;
	};

	struct snap_actor_t
	{
		char name[64]{};
		SDK::FVector pos{};
		int line_count = 0; // 0 或 12（hitbox 框线）
		snap_line_t lines[12]{};
	};

	struct game_snapshot_t
	{
		volatile uint32_t seq = 0; // seqlock：奇数 = 主线程写入中
		bool pawn_valid              = false;
		bool player_controller_valid = false;
		bool customgi_valid          = false;
		bool ahud_valid              = false;
		bool gs_game_valid           = false;
		int gs_game_timer            = 0;
		SDK::FVector pawn_translation{};
		SDK::FVector pawn_location{};
		// 脚底投影
		bool foot_on_screen = false;
		SDK::FVector2D foot_screen{};
		// debug 球：球心投影 + 像素半径
		bool sphere_center_on_screen = false;
		SDK::FVector2D sphere_center_screen{};
		float sphere_pixel_radius = 0;
		bool inside_sphere        = false;
		// 500m 内 actor 列表（GUI 列表 / hitbox 框）
		int actor_count = 0;
		snap_actor_t actors[64];
	};

	static game_snapshot_t g_snap;

	// 渲染线程读取一份一致的快照；返回 false 表示没读到一致数据，调用方沿用上帧副本
	static bool snapshot_read(game_snapshot_t* out)
	{
		uint32_t s1 = g_snap.seq;
		std::atomic_thread_fence(std::memory_order_acquire);
		if (s1 & 1)
		{
			return false;
		}
		memcpy(out, (const void*)&g_snap, sizeof(game_snapshot_t));
		std::atomic_thread_fence(std::memory_order_acquire);
		return g_snap.seq == s1;
	}

	// 主线程写入口（仅在游戏主线程调用）
	static void snapshot_write_begin()
	{
		g_snap.seq = g_snap.seq + 1;
		std::atomic_thread_fence(std::memory_order_release);
	}

	static void snapshot_write_end()
	{
		std::atomic_thread_fence(std::memory_order_release);
		g_snap.seq = g_snap.seq + 1;
	}

	// 传送请求（渲染/消息线程发起，游戏主线程执行）
	static volatile uint32_t g_tp_request_seq = 0;
	static bool g_teleport_teammates = true; // 传送时带上队友（默认开启，状态持久化到 config/UnchainedTogether-CN.cfg）
	static uint32_t g_tp_executed_seq         = 0;
	static SDK::FVector g_tp_target{};

	static void request_teleport(const SDK::FVector& pos)
	{
		g_tp_target = pos;
		std::atomic_thread_fence(std::memory_order_release);
		g_tp_request_seq = g_tp_request_seq + 1;
	}

	// 自由视角请求（消息线程发起，游戏主线程执行）
	static volatile bool g_freecam_request = false;

	// 解锁翅膀请求（GUI 按钮发起，游戏主线程执行）
	static volatile bool g_unlock_wings_request = false;

	static void snapshot_on_game_thread();

	static bool g_draw_g_pawn_foot_pos        = false;
	static bool g_draw_g_pawn_hitbox          = false;
	static bool g_draw_hitbox_proximity_based = false;

	static float g_draw_g_pawn_sphere_radius_hitbox   = 200;
	static int32_t g_draw_g_pawn_sphere_segment_count = 32;
	static ImVec4 g_draw_pawn_sphere_hitbox_color_edit{1, 1, 1, 1};
	static ImU32 g_draw_pawn_sphere_hitbox_color_final             = IM_COL32(255, 255, 255, 255);
	static std::optional<SDK::FVector> g_draw_pawn_sphere_position = {};

	static std::optional<SDK::FVector> g_latest_saved_position{};
	static hotkey g_chained_together_save_current_position("chained_together_save_current_position", 0x5A); // Z
	static hotkey g_chained_together_tp_to_latest_saved_position("chained_together_tp_to_latest_saved_position", 0x51); // Q
	static bool g_chained_together_fly_mode_state = false;
	static hotkey g_chained_together_fly_mode("chained_together_fly_mode", VK_F7);
	static bool g_chained_together_perfect_bunny_state = false; // 切换模式下的开/关状态
	static hotkey g_chained_together_perfect_bunny_hotkey("chained_together_perfect_bunny_toggle", 0);
	// 兔子跳模式：true=按住快捷键才连跳；false=按一下开、再按一下关
	static bool g_chained_together_bunny_hold_mode = true;
	// 兔子跳按键注入状态：按下->停一帧->松开->停一帧，4帧一个循环
	static bool g_bh_space_down = false; // 我们注入的空格当前是否处于按下态
	static int  g_bh_phase       = 0;    // 0=本帧按下, 1=停(保持按下), 2=本帧松开, 3=停(保持松开)

	static hotkey g_chained_together_record_replay_hotkey("chained_together_record_replay", 0);
	static bool g_chained_together_record_replay_state = false;

	static hotkey g_chained_together_play_replay_hotkey("chained_together_play_replay", 0);
	static bool g_chained_together_play_replay_state = false;

	static hotkey g_chained_together_clear_replay_hotkey("chained_together_clear_replay", 0);

	static hotkey g_chained_together_freeze_hotkey("chained_together_freeze", 0);
	static bool g_chained_together_freeze_state = false;

	static hotkey g_chained_together_advance_one_frame_hotkey("chained_together_advance_one_frame", 0);
	static bool g_chained_together_advance_one_frame = false;

	static hotkey g_chained_together_freecam_hotkey("chained_together_freecam", 0);

	// ===== 增强功能（自编译版新增）=====
	// 移动调节
	static bool g_move_tune_enabled  = false;
	static float g_move_speed_mult   = 1.0f;
	static float g_move_jump_mult    = 1.0f;
	static float g_move_gravity_mult = 1.0f;
	// HUD
	static bool g_hud_enabled = true;
	// 自动存档点（站稳后自动记录，默认 F8 一键回）
	static bool g_auto_cp_enabled = true;
	static SDK::FVector g_auto_cp_pos{};
	static volatile bool g_auto_cp_valid = false;
	static hotkey g_chained_together_auto_cp_hotkey("chained_together_tp_to_auto_checkpoint", VK_F8);
	// 快速存档槽：F1-F5 保存 / Shift+F1-F5 传送
	static SDK::FVector g_slot_pos[5]{};
	static bool g_slot_valid[5]{};
	static hotkey g_slot_save_hk1("chained_together_save_slot_1", VK_F1);
	static hotkey g_slot_save_hk2("chained_together_save_slot_2", VK_F2);
	static hotkey g_slot_save_hk3("chained_together_save_slot_3", VK_F3);
	static hotkey g_slot_save_hk4("chained_together_save_slot_4", VK_F4);
	static hotkey g_slot_save_hk5("chained_together_save_slot_5", VK_F5);

	struct shouldDrawActorInfo
	{
		size_t index;
		bool shouldDraw;
	};

	static std::unordered_map<size_t, shouldDrawActorInfo> g_shouldDraw;

	struct replay_entry_t
	{
		bool m_pressed_forward : 1;
		bool m_pressed_right   : 1;
		bool m_pressed_left    : 1;
		bool m_pressed_down    : 1;

		bool m_pressed_sprint  : 1;
		bool m_pressed_jump    : 1;

		SDK::FRotator m_camera_rotation;
	};

	static std::filesystem::path g_replay_file_path;
	static std::vector<replay_entry_t> g_replay_entries;
	static size_t g_replay_entry_index{};

	static double* FApp_DeltaTime                       = nullptr;
	static double* FApp_CurrentTime                     = nullptr;
	static double* FApp_LastTime                        = nullptr;
	static double* FGenericPlatformTime_SecondsPerCycle = nullptr;

	//static double g_delay = 0.02f;
	//static double g_delay = 0.1f;
	//static double g_delay = 1 / 2.0f;
	static double g_delay = 1 / 30.0f;
	//static double g_delay = 1 / 144.0f;

	static DWORD g_game_thread = 0;

	static struct
	{
		DWORD ticks;
		LARGE_INTEGER frequency;
	} g_qpc = {0};

	typedef BOOL(WINAPI* fn_QueryPerformanceFrequency)(LARGE_INTEGER* lpPerformanceCount);
	fn_QueryPerformanceFrequency g_orig_QueryPerformanceFrequency;

	static BOOL WINAPI QueryPerformanceFrequencyHook(LARGE_INTEGER* f)
	{
		f->QuadPart = (ULONG64)1e7;
		return TRUE;
	}

	typedef BOOL(WINAPI* fn_QueryPerformanceCounter)(LARGE_INTEGER* lpPerformanceCount);
	fn_QueryPerformanceCounter g_orig_QueryPerformanceCounter;

	static BOOL WINAPI QueryPerformanceCounterHook(LARGE_INTEGER* f)
	{
		if (!g_game_thread)
		{
			++g_qpc.ticks;
		}
		f->QuadPart = g_qpc.ticks;
		return TRUE;
	}

	// 游戏主线程 tick hook：每帧驱动游戏状态快照（联机崩溃修复）
	static void hook_UEngine_UpdateTimeAndHandleMaxTickRate(void* this_)
	{
		big::g_hooking->get_original<hook_UEngine_UpdateTimeAndHandleMaxTickRate>()(this_);

		snapshot_on_game_thread();
	}

	static void hook_srand(unsigned int seed)
	{
	}

	static int hook_rand()
	{
		return 1337;
	}

	gui::gui()
	{
		// 游戏主线程 tick hook：每帧驱动游戏状态快照采集（联机崩溃修复，渲染线程不再遍历 UE 对象）
		static auto inside_UpdateTimeAndHandleMaxTickRate = gmAddress::scan("66 0F 5A C0 C6 05");
		static auto UpdateTimeAndHandleMaxTickRate        = inside_UpdateTimeAndHandleMaxTickRate.offset(-0xCB);
		static auto hook_game_tick_ =
		    big::hooking::detour_hook_helper::add<hook_UEngine_UpdateTimeAndHandleMaxTickRate>("game thread tick", UpdateTimeAndHandleMaxTickRate);

		init_pref();

		g_renderer->add_dx_callback({[this]
		                             {
			                             dx_on_tick();
		                             },
		                             -5});

		g_renderer->add_wndproc_callback(
		    [this](HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
		    {
			    wndproc(hwnd, msg, wparam, lparam);
		    });

		g_renderer->add_init_callback(
		    [this]()
		    {
			    dx_init();
			    //g_renderer->rescale(g_gui->scale);
		    });

		g_gui = this;
	}

	gui::~gui()
	{
		g_gui = nullptr;
	}

	bool gui::is_open() const
	{
		return m_is_open;
	}

	void gui::toggle(bool toggle)
	{
		m_is_open = toggle;

		toggle_mouse();
	}

	void gui::dx_init()
	{
		static auto bgColor     = ImVec4(0.09f, 0.094f, 0.129f, .9f);
		static auto primary     = ImVec4(0.172f, 0.380f, 0.909f, 1.f);
		static auto secondary   = ImVec4(0.443f, 0.654f, 0.819f, 1.f);
		static auto whiteBroken = ImVec4(0.792f, 0.784f, 0.827f, 1.f);

		auto& style             = ImGui::GetStyle();
		style.WindowPadding     = ImVec2(15, 15);
		style.WindowRounding    = 10.f;
		style.WindowBorderSize  = 0.f;
		style.FramePadding      = ImVec2(5, 5);
		style.FrameRounding     = 4.0f;
		style.ItemSpacing       = ImVec2(12, 8);
		style.ItemInnerSpacing  = ImVec2(8, 6);
		style.IndentSpacing     = 25.0f;
		style.ScrollbarSize     = 15.0f;
		style.ScrollbarRounding = 9.0f;
		style.GrabMinSize       = 5.0f;
		style.GrabRounding      = 3.0f;
		style.ChildRounding     = 4.0f;

		auto& colors = style.Colors;
		//colors[ImGuiCol_Text]                 = ImGui::ColorConvertU32ToFloat4(g_gui->text_color);
		colors[ImGuiCol_TextDisabled] = ImVec4(0.24f, 0.23f, 0.29f, 1.00f);
		//colors[ImGuiCol_WindowBg]             = ImGui::ColorConvertU32ToFloat4(g_gui->background_color);
		//colors[ImGuiCol_ChildBg]              = ImGui::ColorConvertU32ToFloat4(g_gui->background_color);
		colors[ImGuiCol_PopupBg]              = ImVec4(0.07f, 0.07f, 0.09f, 1.00f);
		colors[ImGuiCol_Border]               = ImVec4(0.80f, 0.80f, 0.83f, 0.88f);
		colors[ImGuiCol_BorderShadow]         = ImVec4(0.92f, 0.91f, 0.88f, 0.00f);
		colors[ImGuiCol_FrameBg]              = ImVec4(0.10f, 0.09f, 0.12f, 1.00f);
		colors[ImGuiCol_FrameBgHovered]       = ImVec4(0.24f, 0.23f, 0.29f, 1.00f);
		colors[ImGuiCol_FrameBgActive]        = ImVec4(0.56f, 0.56f, 0.58f, 1.00f);
		colors[ImGuiCol_TitleBg]              = ImVec4(0.10f, 0.09f, 0.12f, 1.00f);
		colors[ImGuiCol_TitleBgCollapsed]     = ImVec4(1.00f, 0.98f, 0.95f, 0.75f);
		colors[ImGuiCol_TitleBgActive]        = ImVec4(0.07f, 0.07f, 0.09f, 1.00f);
		colors[ImGuiCol_MenuBarBg]            = ImVec4(0.10f, 0.09f, 0.12f, 1.00f);
		colors[ImGuiCol_ScrollbarBg]          = ImVec4(0.10f, 0.09f, 0.12f, 1.00f);
		colors[ImGuiCol_ScrollbarGrab]        = ImVec4(0.80f, 0.80f, 0.83f, 0.31f);
		colors[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.56f, 0.56f, 0.58f, 1.00f);
		colors[ImGuiCol_ScrollbarGrabActive]  = ImVec4(0.06f, 0.05f, 0.07f, 1.00f);
		colors[ImGuiCol_CheckMark]            = ImVec4(1.00f, 0.98f, 0.95f, 0.61f);
		colors[ImGuiCol_SliderGrab]           = ImVec4(0.80f, 0.80f, 0.83f, 0.31f);
		colors[ImGuiCol_SliderGrabActive]     = ImVec4(0.06f, 0.05f, 0.07f, 1.00f);
		colors[ImGuiCol_Button]               = ImVec4(0.24f, 0.23f, 0.29f, 1.00f);
		colors[ImGuiCol_ButtonHovered]        = ImVec4(0.24f, 0.23f, 0.29f, 1.00f);
		colors[ImGuiCol_ButtonActive]         = ImVec4(0.56f, 0.56f, 0.58f, 1.00f);
		colors[ImGuiCol_Header]               = ImVec4(0.30f, 0.29f, 0.32f, 1.00f);
		colors[ImGuiCol_HeaderHovered]        = ImVec4(0.56f, 0.56f, 0.58f, 1.00f);
		colors[ImGuiCol_HeaderActive]         = ImVec4(0.06f, 0.05f, 0.07f, 1.00f);
		colors[ImGuiCol_ResizeGrip]           = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);
		colors[ImGuiCol_ResizeGripHovered]    = ImVec4(0.56f, 0.56f, 0.58f, 1.00f);
		colors[ImGuiCol_ResizeGripActive]     = ImVec4(0.06f, 0.05f, 0.07f, 1.00f);
		colors[ImGuiCol_PlotLines]            = ImVec4(0.40f, 0.39f, 0.38f, 0.63f);
		colors[ImGuiCol_PlotLinesHovered]     = ImVec4(0.25f, 1.00f, 0.00f, 1.00f);
		colors[ImGuiCol_PlotHistogram]        = ImVec4(0.40f, 0.39f, 0.38f, 0.63f);
		colors[ImGuiCol_PlotHistogramHovered] = ImVec4(0.25f, 1.00f, 0.00f, 1.00f);
		colors[ImGuiCol_TextSelectedBg]       = ImVec4(0.25f, 1.00f, 0.00f, 0.43f);

		save_default_style();
	}

	static void SetPlayerPosition(SDK::ABP_Character_C* Pawn, SDK::FVector& new_position)
	{
		SDK::FRotator unused{};
		SDK::FHitResult unused2{};
		SDK::FVector target = new_position;
		target.Z += 15.0; // 抬高一点，避免落地瞬间脚陷进地形
		Pawn->SetActorLocationAndRotation_UpdateTarget_(target, unused, false, true, &unused2);
		// 传送后清理角色状态：残余速度清零 + 重新检测站立，避免卡脚 / 悬浮
		Pawn->CharacterVelocity = SDK::FVector{0.0, 0.0, 0.0};
		Pawn->PreviousVelocity  = SDK::FVector{0.0, 0.0, 0.0};
		Pawn->Grounded          = false;
		Pawn->DetectGrounded();
		Pawn->ResyncDetection_Grounded_();
	}

	static void SetPlayerPosition(SDK::ABP_Character_C* Pawn, SDK::FVector3f& new_position)
	{
		SDK::FVector pos{new_position.X, new_position.Y, new_position.Z};
		SetPlayerPosition(Pawn, pos);
	}

	template<typename T>
	static void save_to_json_file(const std::filesystem::path& positions_file_path, nlohmann::json& json, T func)
	{
		std::ofstream file(positions_file_path);
		if (file.is_open())
		{
			file << json.dump(4);

			func();
		}
	}

	static SDK::FVector RotateCorner(SDK::FVector origin, SDK::FVector corner, float theta)
	{
		float x = corner.X - origin.X;
		float y = corner.Y - origin.Y;

		return {origin.X + (x * cos(theta) - y * sin(theta)), origin.Y + (x * sin(theta) + y * cos(theta)), corner.Z};
	}

	static constexpr float DegreesToRadians(float degrees)
	{
		return degrees * (M_PI / 180.0f);
	}

	static bool is_player_inside_sphere(const SDK::FVector& center, const SDK::FVector& player, double radius)
	{
		// Calculate the squared distance between the center and the player
		double distanceSquared =
		    std::pow(player.X - center.X, 2) + std::pow(player.Y - center.Y, 2) + std::pow(player.Z - center.Z, 2);

		// Calculate the squared radius
		double radiusSquared = std::pow(radius, 2);

		// Check if the squared distance is less than or equal to the squared radius
		return distanceSquared <= radiusSquared;
	}

	static void hook_event(SDK::UObject* obj, SDK::UFunction* func, void* idk)
	{
		big::g_hooking->get_original<hook_event>()(obj, func, idk);

		//if (fKey.KeyName.ToString() == "SpaceBar")
		{
			static std::unordered_set<std::string> allFuncs;
			const auto funcName = func->GetFullName();
			if (!allFuncs.contains(funcName))
			{
				LOG(INFO) << funcName;
				allFuncs.insert(funcName);
			}
		}
	}

	// 计算 actor 包围盒的 12 条边线并投影到屏幕坐标，存进快照条目。
	// 仅游戏主线程调用（不能碰 ImGui）；投影失败则 line_count 保持 0。
	static void collect_box_lines(SDK::APlayerController* playerController, SDK::AActor* actor, snap_actor_t* out)
	{
		out->line_count = 0;

		SDK::FVector origin, extent;
		actor->GetActorBounds(true, &origin, &extent, true);
		const auto rotation = actor->K2_GetActorRotation();
		float yaw           = DegreesToRadians(rotation.Yaw);

		// Define corners of the bounding box
		SDK::FVector t1 = {origin.X - extent.X, origin.Y - extent.Y, origin.Z + extent.Z};
		SDK::FVector t2 = {origin.X + extent.X, origin.Y - extent.Y, origin.Z + extent.Z};
		SDK::FVector t3 = {origin.X + extent.X, origin.Y + extent.Y, origin.Z + extent.Z};
		SDK::FVector t4 = {origin.X - extent.X, origin.Y + extent.Y, origin.Z + extent.Z};

		SDK::FVector b1 = {origin.X - extent.X, origin.Y - extent.Y, origin.Z - extent.Z};
		SDK::FVector b2 = {origin.X + extent.X, origin.Y - extent.Y, origin.Z - extent.Z};
		SDK::FVector b3 = {origin.X + extent.X, origin.Y - extent.Y, origin.Z - extent.Z};
		SDK::FVector b4 = {origin.X - extent.X, origin.Y + extent.Y, origin.Z - extent.Z};

		// Rotate corners around the origin
		t1 = RotateCorner(origin, t1, yaw);
		t2 = RotateCorner(origin, t2, yaw);
		t3 = RotateCorner(origin, t3, yaw);
		t4 = RotateCorner(origin, t4, yaw);

		b1 = RotateCorner(origin, b1, yaw);
		b2 = RotateCorner(origin, b2, yaw);
		b3 = RotateCorner(origin, b3, yaw);
		b4 = RotateCorner(origin, b4, yaw);

		// Project corners to screen space
		SDK::FVector2D ts1, ts2, ts3, ts4;
		SDK::FVector2D bs1, bs2, bs3, bs4;

		if (!playerController->ProjectWorldLocationToScreen(t1, &ts1, true) || !playerController->ProjectWorldLocationToScreen(t2, &ts2, true)
		    || !playerController->ProjectWorldLocationToScreen(t3, &ts3, true) || !playerController->ProjectWorldLocationToScreen(t4, &ts4, true)
		    || !playerController->ProjectWorldLocationToScreen(b1, &bs1, true) || !playerController->ProjectWorldLocationToScreen(b2, &bs2, true)
		    || !playerController->ProjectWorldLocationToScreen(b3, &bs3, true) || !playerController->ProjectWorldLocationToScreen(b4, &bs4, true))
		{
			return;
		}

		const SDK::FVector2D edges[12][2] =
		    {{ts1, ts2}, {ts2, ts3}, {ts3, ts4}, {ts4, ts1}, {bs1, bs2}, {bs2, bs3}, {bs3, bs4}, {bs4, bs1}, {ts1, bs1}, {ts2, bs2}, {ts3, bs3}, {ts4, bs4}};
		for (int i = 0; i < 12; i++)
		{
			out->lines[i].a = edges[i][0];
			out->lines[i].b = edges[i][1];
		}
		out->line_count = 12;
	}

	// ===== 联机传送（带队友）：钉子窗口 =====
	// 只改一次队友在服务器上的坐标不够：好友客户端对自己的角色有移动权威，会立刻用旧位置覆盖回来；
	// 同时好友客户端的链子被拉长，会把角色硬拖向房主，卡进地板下面。
	// 做法：约 0.6 秒内每帧把所有角色钉在同一个目标点（不偏移、允许重叠），清空速度并同步写入
	// 服务器侧位置字段（ServerRepLocation 等），让好友客户端按游戏自身的“服务器和解”逻辑跟上；
	// 目标点抬高 80cm 避免落进物体/地板，窗口结束后角色自然落地；若 0.7 秒后队友被拉回很远则自动重试。
	// 仅在实际游戏中生效（GameState->GameBegun == true）；大厅 / 主菜单里的角色是预览假人，不碰。
	static bool g_tp_is_host = true;

	struct teleport_burst_t
	{
		bool active = false;
		SDK::FVector target{};
		std::chrono::steady_clock::time_point end{};
		std::chrono::steady_clock::time_point next_check{};
		int applied    = 0;
		int retries    = 0;
		int last_mates = 0;
	};
	static teleport_burst_t g_tp_burst;
	static std::chrono::steady_clock::time_point g_tp_postcheck_at{}; // 传送窗口结束后 1.5 秒复查一次（只记日志）
	static constexpr double kTpMateClearanceZ = 80.0; // 传送落点抬高（cm），避免嵌进地板 / 物体
	static constexpr int kTpBurstMs          = 600;  // 钉子窗口时长（毫秒）
	static constexpr int kTpMaxRetries       = 3;    // 队友被拉回时最多自动重试次数
	static constexpr double kTpRetryDist     = 400.0; // 窗口结束后队友离目标超过该距离（cm）判定为被拉回

	// 设置持久化：ReturnOfModding/config/UnchainedTogether-CN.cfg
	static std::filesystem::path cn_cfg_path()
	{
		return g_file_manager.get_project_file("./config/UnchainedTogether-CN.cfg").get_path();
	}
	static void load_cn_cfg()
	{
		std::ifstream f(cn_cfg_path());
		std::string line;
		while (std::getline(f, line))
		{
			if (line.rfind("teleport_teammates=", 0) == 0)
				g_teleport_teammates = (line.substr(19) == "1");
		}
	}
	static void save_cn_cfg()
	{
		std::ofstream f(cn_cfg_path(), std::ios::trunc);
		if (f)
			f << "teleport_teammates=" << (g_teleport_teammates ? 1 : 0) << "\n";
	}

	// 收集队友（除自己以外的所有 ABP_Character_C 实例；大厅里的 BPC_Character_Sumo_C 也是它的子类）
	static int collect_teammates(SDK::ULevel* Level, SDK::ABP_Character_C* self, SDK::ABP_Character_C** out, int max_out)
	{
		if (!Level || !self || max_out <= 0)
			return 0;
		SDK::UClass* char_cls = SDK::ABP_Character_C::StaticClass();
		if (!char_cls)
			return 0;
		int n = 0;
		for (SDK::AActor* Actor : Level->Actors)
		{
			if (!Actor || !Actor->IsA(char_cls))
				continue;
			auto* c = static_cast<SDK::ABP_Character_C*>(Actor);
			if (c == self)
				continue;
			bool dup = false;
			for (int k = 0; k < n; k++)
				if (out[k] == c)
					dup = true;
			if (!dup && n < max_out)
				out[n++] = c;
		}
		return n;
	}

	// 诊断读取（SEH 保护：大厅 / 过渡帧里的角色对象可能处于半初始化状态）
	struct mp_char_diag_t
	{
		int role = -1, remote_role = -1, lc = -1, auth = -1, destroyed = -1, ctrl = -1, ps = -1, chain = -1;
		SDK::FVector pos{};
	};
	static bool mp_read_char(SDK::ABP_Character_C* c, mp_char_diag_t* out)
	{
		__try
		{
			out->role        = (int)c->GetLocalRole();
			out->remote_role = (int)c->GetRemoteRole();
			out->lc          = c->IsLocallyControlled() ? 1 : 0;
			out->auth        = c->HasAuthority() ? 1 : 0;
			out->destroyed   = c->IsActorBeingDestroyed() ? 1 : 0;
			out->ctrl        = c->Controller ? 1 : 0;
			out->ps          = c->PlayerState ? 1 : 0;
			out->chain       = c->BP_NewChain ? 1 : 0;
			out->pos         = c->K2_GetActorLocation();
			return true;
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			return false;
		}
	}
	struct mp_chain_diag_t
	{
		int role = -1, len = -1, p1 = 0, p2 = 0, puller = 0;
	};
	static bool mp_read_chain(SDK::ABP_NewChain_C* c, mp_chain_diag_t* out)
	{
		__try
		{
			out->role   = (int)c->GetLocalRole();
			out->len    = c->ChainLength;
			out->p1     = c->Player_01 ? 1 : 0;
			out->p2     = c->Player_02 ? 1 : 0;
			out->puller = c->Puller ? 1 : 0;
			return true;
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			return false;
		}
	}

	// 每个世界打印一次会话诊断：谁在操控角色、链子连着谁（排查联机问题时看日志）
	static void mpdiag_session(SDK::ULevel* Level, SDK::UWorld* World, SDK::ABP_Character_C* self, bool is_host, bool game_begun)
	{
		static std::string s_logged_world;
		static std::chrono::steady_clock::time_point s_next_try{};
		if (!World || !Level || !self)
			return;
		const auto now = std::chrono::steady_clock::now();
		if (now < s_next_try)
			return;
		s_next_try = now + std::chrono::milliseconds(1000);

		std::string wname = World->Name.ToString();
		if (wname == s_logged_world)
			return;
		SDK::UClass* char_cls = SDK::ABP_Character_C::StaticClass();
		if (!char_cls)
			return;

		int nchar = 0;
		for (SDK::AActor* Actor : Level->Actors)
			if (Actor && Actor->IsA(char_cls))
				nchar++;
		if (nchar == 0)
			return; // 角色尚未生成 / 尚未复制到本机，1 秒后再试
		s_logged_world = wname;

		LOGF(INFO, "mpdiag session world={} isHost={} gameBegun={} self={} chars={}", wname, is_host ? 1 : 0, game_begun ? 1 : 0, self->Name.ToString(), nchar);
		for (SDK::AActor* Actor : Level->Actors)
		{
			if (!Actor || !Actor->IsA(char_cls))
				continue;
			mp_char_diag_t d{};
			const bool ok = mp_read_char(static_cast<SDK::ABP_Character_C*>(Actor), &d);
			LOGF(INFO,
			     "mpdiag char {} ok={} role={} remoteRole={} locallyControlled={} authority={} destroyed={} hasController={} hasPlayerState={} hasChain={} pos=({:.0f},{:.0f},{:.0f}) self={}",
			     Actor->Name.ToString(), ok ? 1 : 0, d.role, d.remote_role, d.lc, d.auth, d.destroyed, d.ctrl, d.ps, d.chain, d.pos.X, d.pos.Y, d.pos.Z,
			     Actor == self ? 1 : 0);
		}
		SDK::UClass* chain_cls = SDK::ABP_NewChain_C::StaticClass();
		if (chain_cls)
		{
			for (SDK::AActor* Actor : Level->Actors)
			{
				if (!Actor || !Actor->IsA(chain_cls))
					continue;
				mp_chain_diag_t d{};
				const bool ok = mp_read_chain(static_cast<SDK::ABP_NewChain_C*>(Actor), &d);
				LOGF(INFO, "mpdiag chain {} ok={} role={} p1={} p2={} puller={} len={}", Actor->Name.ToString(), ok ? 1 : 0, d.role, d.p1, d.p2, d.puller, d.len);
			}
		}
	}

	// 把单个角色钉到目标点：只做 v1.1 已在实机验证过的操作（设坐标 + 清速度 + 首帧站立重检）。
	// 不写任何 Net 字段、不调用 ForceNetUpdate / RescueTeleport / Replicate_Location / 链子 Resync：
	// 这些在大厅角色上会触发游戏自身后续逻辑的崩溃（EXCEPTION_ACCESS_VIOLATION）。
	// 每个调用都用独立 SEH 包住：万一某个调用抛访问异常，只跳过该调用并记日志，不连累游戏崩溃。
	static DWORD tp_safe_set_loc(SDK::ABP_Character_C* Pawn, const SDK::FVector& loc)
	{
		__try
		{
			SDK::FRotator rot{};
			SDK::FHitResult hit{};
			SDK::FVector l = loc;
			Pawn->SetActorLocationAndRotation_UpdateTarget_(l, rot, false, true, &hit);
			return 0;
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			return 1;
		}
	}
	static DWORD tp_safe_first_reset(SDK::ABP_Character_C* Pawn)
	{
		__try
		{
			Pawn->Grounded = false;
			Pawn->DetectGrounded();
			Pawn->ResyncDetection_Grounded_();
			return 0;
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			return 1;
		}
	}
	static DWORD tp_pin_pawn(SDK::ABP_Character_C* Pawn, const SDK::FVector& target, double clearance_z, bool first)
	{
		SDK::FVector loc = target;
		loc.Z += clearance_z;
		DWORD rc = tp_safe_set_loc(Pawn, loc);
		// 字段清零（纯内存写，不会抛异常）
		Pawn->CharacterVelocity = SDK::FVector{0.0, 0.0, 0.0};
		Pawn->PreviousVelocity  = SDK::FVector{0.0, 0.0, 0.0};
		if (rc == 0 && first)
		{
			if (tp_safe_first_reset(Pawn) != 0)
				rc = 2;
		}
		return rc; // 0=ok, 1=设坐标异常, 2=首帧站立重检异常
	}


	// 快照主体：由 snapshot_on_game_thread 在 SEH 保护下调用。
	// 关卡切换/掉线/重生时游戏对象可能被销毁且内存被复用，解引用过期指针
	// 会导致异常；有 SEH 兜底时异常只会丢弃本帧快照，不再让整个进程崩溃
	// （此前三次联机崩溃均源于此处使用未校验的裸指针）。
	static void snapshot_body()
	{
		g_pawn              = nullptr;
		g_player_controller = nullptr;
		static SDK::ABP_Character_C* s_last_char_pawn = nullptr;

		SDK::UWorld* World                   = SDK::UWorld::GetWorld();
		SDK::ULevel* Level                   = World ? World->PersistentLevel : nullptr;
		SDK::APlayerController* playerController = nullptr;

		if (Level)
		{
			SDK::TArray<SDK::AActor*>& Actors = Level->Actors;

			auto gameInstance = World->OwningGameInstance; // 0x1B8
			if (gameInstance)
			{
				auto localPlayers = gameInstance->LocalPlayers; // 0x38
				if (localPlayers && localPlayers.Num() > 0)
				{
					auto localPlayer = localPlayers[0];
					if (localPlayer)
					{
						playerController = localPlayer->PlayerController; // 0x30
					}
				}
			}

			if (playerController)
			{
				g_player_controller = playerController;

				// controller->Pawn 在对象被销毁/复用后可能是任意垃圾值，
				// 必须先校验类型再交给 g_pawn，否则飞行/传送会直接解引用野指针
				auto* pawn = (SDK::ABP_Character_C*)playerController->Pawn;
				if (pawn && pawn->IsA(SDK::ABP_Character_C::StaticClass()))
				{
					g_pawn            = pawn;
					s_last_char_pawn  = pawn;
				}
				// 游戏更新后客户端 PlayerController->Pawn 读出来为空，遍历关卡角色兜底：
				// 优先“正被本地控制器操控”的角色，匹配不到则取第一个游戏角色。
				if (!g_pawn)
				{
					for (SDK::AActor* Actor : Actors)
					{
						if (Actor && Actor->IsA(SDK::ABP_Character_C::StaticClass()))
						{
							auto* bp = static_cast<SDK::ABP_Character_C*>(Actor);
							if (bp->Controller == playerController)
							{
								g_pawn = bp;
								break;
							}
							if (!g_pawn)
							{
								g_pawn = bp;
							}
						}
					}
				}
			}

			// 自由相机 / 换控制器后 PlayerController->Pawn 不再是角色：
			// 只要缓存的角色还在关卡里，就继续使用它（否则 HUD、存档点、飞行会全部失效）
			if (!g_pawn && s_last_char_pawn)
			{
				for (SDK::AActor* Actor : Actors)
				{
					if (Actor == s_last_char_pawn)
					{
						g_pawn = s_last_char_pawn;
						break;
					}
				}
			}

			// 会话诊断 + 是否房主（本机为服务器/单机时 AuthorityGameMode 非空）
			const bool is_host = (World->AuthorityGameMode != nullptr) || (g_pawn && g_pawn->HasAuthority());
			bool game_begun    = false;
			if (g_pawn)
			{
				SDK::UClass* gs_cls = SDK::AGS_Game_C::StaticClass();
				if (gs_cls)
				{
					for (SDK::AActor* Actor : Level->Actors)
					{
						if (Actor && Actor->IsA(gs_cls))
						{
							game_begun = static_cast<SDK::AGS_Game_C*>(Actor)->GameBegun;
							break;
						}
					}
				}
				g_tp_is_host = is_host;
				mpdiag_session(Level, World, g_pawn, is_host, game_begun);
			}

			// ---- 写请求：传送（渲染/消息线程发起，这里执行；角色不在就丢弃）----
			if (g_tp_request_seq != g_tp_executed_seq)
			{
				std::atomic_thread_fence(std::memory_order_acquire);
				const SDK::FVector target = g_tp_target;
				SDK::ABP_Character_C* mates[8]{};
				const int nmate = g_pawn ? collect_teammates(Level, g_pawn, mates, 8) : 0;
				LOGF(INFO, "tp request target=({:.1f},{:.1f},{:.1f}) checkbox={} is_host={} pawn={} mates={} game_begun={}", target.X, target.Y, target.Z,
				     g_teleport_teammates ? 1 : 0, is_host ? 1 : 0, g_pawn ? 1 : 0, nmate, game_begun ? 1 : 0);
				g_tp_postcheck_at = {};
				if (!g_pawn)
				{
					LOG(INFO) << "tp skipped: pawn not ready";
				}
				else if (g_teleport_teammates && is_host && nmate > 0)
				{
					// 带队友（大厅 / 实际关卡都走这里）：启动钉子窗口，每帧把房主 + 所有队友钉在同一目标点（允许重叠）
					g_tp_burst.active     = true;
					g_tp_burst.target     = target;
					g_tp_burst.end        = std::chrono::steady_clock::now() + std::chrono::milliseconds(kTpBurstMs);
					g_tp_burst.next_check = {};
					g_tp_burst.applied    = 0;
					g_tp_burst.retries    = 0;
					g_tp_burst.last_mates = nmate;
					for (int i = 0; i < nmate; i++)
					{
						auto* c      = mates[i];
						const auto p = c->K2_GetActorLocation();
						const double dx = p.X - target.X, dy = p.Y - target.Y, dz = p.Z - target.Z;
						LOGF(INFO, "tp burst mate {} role={} locallyControlled={} authority={} dist={:.0f} pos=({:.0f},{:.0f},{:.0f})",
						     c->Name.ToString(), (int)c->GetLocalRole(), c->IsLocallyControlled() ? 1 : 0, c->HasAuthority() ? 1 : 0,
						     std::sqrt(dx * dx + dy * dy + dz * dz), p.X, p.Y, p.Z);
					}
					LOGF(INFO, "tp burst start target=({:.1f},{:.1f},{:.1f}) clearance={:.0f} ms={} mates={} retry=0", target.X, target.Y, target.Z,
					     kTpMateClearanceZ, kTpBurstMs, nmate);
				}
				else
				{
					// 单人 / 没有队友 / 非房主 / 未勾选：原来的单次本地传送
					SDK::FVector local_target = target;
					SetPlayerPosition(g_pawn, local_target);
					LOGF(INFO, "tp single done (check_teammates={} is_host={} mates={})", g_teleport_teammates ? 1 : 0, is_host ? 1 : 0, nmate);
				}
				g_tp_executed_seq = g_tp_request_seq;
			}

			// ---- 传送钉子窗口：每帧把房主和队友钉在同一目标点，直到窗口结束 ----
			if (g_tp_burst.active)
			{
				if (!g_pawn)
				{
					g_tp_burst.active     = false;
					g_tp_burst.next_check = {};
				}
				else if (std::chrono::steady_clock::now() <= g_tp_burst.end)
				{
					const bool first = g_tp_burst.applied == 0;
					SDK::ABP_Character_C* mates[8]{};
					const int nmate = collect_teammates(Level, g_pawn, mates, 8);
					// 房主与所有队友使用同一个坐标（不偏移，允许人物重叠）
					DWORD rc_self = tp_pin_pawn(g_pawn, g_tp_burst.target, kTpMateClearanceZ, first);
					DWORD rc_mate = 0;
					for (int i = 0; i < nmate; i++)
					{
						DWORD r = tp_pin_pawn(mates[i], g_tp_burst.target, kTpMateClearanceZ, first);
						if (i == 0)
							rc_mate = r;
					}
					if (first)
						LOGF(INFO, "tp burst f0 self_rc={} mate_rc={} mates={}", rc_self, rc_mate, nmate);
					g_tp_burst.applied++;
				}
				else
				{
					g_tp_burst.active = false;
					const auto now    = std::chrono::steady_clock::now();
					const auto hp     = g_pawn->K2_GetActorLocation();
					LOGF(INFO, "tp burst end frames={} retry={} self=({:.0f},{:.0f},{:.0f})", g_tp_burst.applied, g_tp_burst.retries, hp.X, hp.Y, hp.Z);
					SDK::ABP_Character_C* mates[8]{};
					const int nmate = collect_teammates(Level, g_pawn, mates, 8);
					for (int i = 0; i < nmate; i++)
					{
						auto* c      = mates[i];
						const auto p = c->K2_GetActorLocation();
						LOGF(INFO, "tp burst end mate {} pos=({:.0f},{:.0f},{:.0f}) srvRep=({:.0f},{:.0f},{:.0f}) cliRep=({:.0f},{:.0f},{:.0f})",
						     c->Name.ToString(), p.X, p.Y, p.Z, c->ServerRepLocation.X, c->ServerRepLocation.Y, c->ServerRepLocation.Z,
						     c->ClientRepLocation.X, c->ClientRepLocation.Y, c->ClientRepLocation.Z);
					}
					if (nmate > 0)
						g_tp_burst.next_check = now + std::chrono::milliseconds(700);
					g_tp_postcheck_at = now + std::chrono::milliseconds(1500);
				}
			}

			// ---- 窗口结束 0.7 秒后复查：若队友位置被拉回很远，自动重试 ----
			if (!g_tp_burst.active && g_tp_burst.next_check.time_since_epoch().count() != 0 && g_pawn
			    && std::chrono::steady_clock::now() >= g_tp_burst.next_check)
			{
				g_tp_burst.next_check = {};
				SDK::ABP_Character_C* mates[8]{};
				const int nmate = collect_teammates(Level, g_pawn, mates, 8);
				double worst    = 0.0;
				for (int i = 0; i < nmate; i++)
				{
					const auto p  = mates[i]->K2_GetActorLocation();
					const double dx = p.X - g_tp_burst.target.X, dy = p.Y - g_tp_burst.target.Y, dz = p.Z - g_tp_burst.target.Z;
					worst         = (std::max)(worst, std::sqrt(dx * dx + dy * dy + dz * dz));
				}
				LOGF(INFO, "tp retry check mates={} worst_dist={:.0f} retries={}", nmate, worst, g_tp_burst.retries);
				if (nmate > 0 && worst > kTpRetryDist && g_tp_burst.retries < kTpMaxRetries)
				{
					g_tp_burst.retries++;
					g_tp_burst.active  = true;
					g_tp_burst.end     = std::chrono::steady_clock::now() + std::chrono::milliseconds(kTpBurstMs);
					g_tp_burst.applied = 0;
					LOGF(INFO, "tp burst retry={} worst_dist={:.0f}", g_tp_burst.retries, worst);
				}
			}

			// ---- 传送后 1.5 秒复查：只写日志，看队友最终是否停在目标点 ----
			if (g_tp_postcheck_at.time_since_epoch().count() != 0 && std::chrono::steady_clock::now() >= g_tp_postcheck_at)
			{
				g_tp_postcheck_at = {};
				const auto hp     = g_pawn ? g_pawn->K2_GetActorLocation() : SDK::FVector{};
				LOGF(INFO, "tp postcheck self=({:.0f},{:.0f},{:.0f})", hp.X, hp.Y, hp.Z);
				SDK::ABP_Character_C* mates[8]{};
				const int nmate = g_pawn ? collect_teammates(Level, g_pawn, mates, 8) : 0;
				for (int i = 0; i < nmate; i++)
				{
					auto* c      = mates[i];
					const auto p = c->K2_GetActorLocation();
					LOGF(INFO, "tp postcheck mate {} pos=({:.0f},{:.0f},{:.0f}) srvRep=({:.0f},{:.0f},{:.0f}) cliRep=({:.0f},{:.0f},{:.0f})",
					     c->Name.ToString(), p.X, p.Y, p.Z, c->ServerRepLocation.X, c->ServerRepLocation.Y, c->ServerRepLocation.Z,
					     c->ClientRepLocation.X, c->ClientRepLocation.Y, c->ClientRepLocation.Z);
				}
			}

			// ---- 写请求：解锁翅膀（低频手动操作，执行时重新遍历，不用缓存指针）----
			if (g_unlock_wings_request)
			{
				for (int i = 0; i < SDK::UObject::GObjects->Num(); i++)
				{
					SDK::UObject* Obj = SDK::UObject::GObjects->GetByIndex(i);
					if (Obj && Obj->IsA(SDK::UCustomGI_C::StaticClass()))
					{
						auto* customgi = static_cast<SDK::UCustomGI_C*>(Obj);
						for (size_t j = 0; j < 10; j++)
						{
							customgi->SetCollectedWing(j);
						}
					}
				}
				g_unlock_wings_request = false;
			}

			// ---- 飞行模式：F7/勾选只切状态；角色就绪或状态变化时立即应用 ----
			static SDK::ABP_Character_C* s_last_fly_pawn = nullptr;
			static bool s_last_fly_state                 = false;
			if (g_pawn && g_pawn->IsA(SDK::ABP_Character_C::StaticClass())
			    && (g_pawn != s_last_fly_pawn || g_chained_together_fly_mode_state != s_last_fly_state))
			{
				s_last_fly_pawn  = g_pawn;
				s_last_fly_state = g_chained_together_fly_mode_state;
				g_pawn->SetFlyMode(g_chained_together_fly_mode_state);
			}



			// ---- 快照：pawn 状态 ----
			g_snap.pawn_valid              = g_pawn != nullptr;
			g_snap.player_controller_valid = g_player_controller != nullptr;
			if (g_pawn)
			{
				g_snap.pawn_translation = g_pawn->GetTransform().Translation;
				g_snap.pawn_location    = g_pawn->K2_GetActorLocation();
			}

			// ---- 快照：脚底投影 ----
			g_snap.foot_on_screen = false;
			if (g_pawn && playerController && g_draw_g_pawn_foot_pos)
			{
				SDK::FVector2D screen;
				if (playerController->ProjectWorldLocationToScreen(g_snap.pawn_translation, &screen, true))
				{
					g_snap.foot_on_screen = true;
					g_snap.foot_screen    = screen;
				}
			}

			// ---- 快照：debug 球（球心 + 半径边缘点投影，渲染线程画 2D 圆）----
			g_snap.sphere_center_on_screen = false;
			g_snap.inside_sphere           = false;
			if (g_pawn && playerController && g_draw_g_pawn_hitbox)
			{
				const SDK::FVector center = g_draw_pawn_sphere_position ? *g_draw_pawn_sphere_position : g_snap.pawn_translation;
				g_snap.inside_sphere      = is_player_inside_sphere(center, g_snap.pawn_translation, g_draw_g_pawn_sphere_radius_hitbox);

				SDK::FVector2D center_screen;
				if (playerController->ProjectWorldLocationToScreen(center, &center_screen, true))
				{
					// 投一个半径边缘点估算像素半径
					const SDK::FVector edge{center.X + g_draw_g_pawn_sphere_radius_hitbox, center.Y, center.Z};
					SDK::FVector2D edge_screen;
					if (playerController->ProjectWorldLocationToScreen(edge, &edge_screen, true))
					{
						const double dx = edge_screen.X - center_screen.X;
						const double dy = edge_screen.Y - center_screen.Y;
						g_snap.sphere_center_on_screen = true;
						g_snap.sphere_center_screen    = center_screen;
						g_snap.sphere_pixel_radius     = (float)std::sqrt(dx * dx + dy * dy);
					}
				}
			}

			// ---- 低频采集（约每秒一次）：customgi / ahud / 游戏计时器 ----
			static int s_lookup_cooldown = 0;
			if (--s_lookup_cooldown <= 0)
			{
				s_lookup_cooldown = 60;

				g_customgi = nullptr;
				for (int i = 0; i < SDK::UObject::GObjects->Num(); i++)
				{
					SDK::UObject* Obj = SDK::UObject::GObjects->GetByIndex(i);
					if (Obj && Obj->IsA(SDK::UCustomGI_C::StaticClass()))
					{
						g_customgi = (decltype(g_customgi))Obj;
						break;
					}
				}

				g_ahud               = nullptr;
				g_snap.gs_game_valid = false;
				for (SDK::AActor* Actor : Actors)
				{
					if (!Actor)
					{
						continue;
					}
					if (!g_ahud && Actor->IsA(SDK::AHUD::StaticClass()))
					{
						g_ahud = (decltype(g_ahud))Actor;
					}
					if (Actor->IsA(SDK::AGS_Game_C::StaticClass()))
					{
						g_snap.gs_game_valid = true;
						g_snap.gs_game_timer = static_cast<SDK::AGS_Game_C*>(Actor)->Timer;
					}
				}
			}
			g_snap.customgi_valid = g_customgi != nullptr;
			g_snap.ahud_valid     = g_ahud != nullptr;

			// ---- 快照：500m 内 actor 列表（GUI 列表 / hitbox 框线）----
			g_snap.actor_count = 0;
			if (g_pawn && playerController && (g_draw_hitbox_proximity_based || (g_gui && g_gui->is_open())))
			{
				for (SDK::AActor* Actor : Actors)
				{
					if (g_snap.actor_count >= 64)
					{
						break;
					}
					if (!Actor)
					{
						continue;
					}

					const auto pos = Actor->K2_GetActorLocation();
					if (g_snap.pawn_location.GetDistanceTo(pos) > 500)
					{
						continue;
					}

					auto& entry     = g_snap.actors[g_snap.actor_count];
					const auto name = Actor->Name.ToString();
					strncpy_s(entry.name, name.c_str(), 63);
					entry.pos        = pos;
					entry.line_count = 0;
					if (g_draw_hitbox_proximity_based)
					{
						collect_box_lines(playerController, Actor, &entry);
					}
					g_snap.actor_count++;
				}
			}
		}
		else
		{
			// 主菜单/换关卡：清空快照有效位
			g_snap.pawn_valid              = false;
			g_snap.player_controller_valid = false;
			g_snap.foot_on_screen          = false;
			g_snap.sphere_center_on_screen = false;
			g_snap.actor_count             = 0;
		}

	}

	// 游戏主线程每帧入口：SEH 保护快照主体。
	// 异常时清空所有游戏对象指针、丢弃本帧快照，并保证 seqlock 正常收尾（偶数次）。
	static void snapshot_on_game_thread()
	{
		snapshot_write_begin();
		__try
		{
			snapshot_body();
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			g_pawn              = nullptr;
			g_player_controller = nullptr;
			g_snap.pawn_valid              = false;
			g_snap.player_controller_valid = false;
			g_snap.customgi_valid          = false;
			g_snap.ahud_valid              = false;
			g_snap.foot_on_screen          = false;
			g_snap.sphere_center_on_screen = false;
			g_snap.actor_count             = 0;
		}
		snapshot_write_end();
	}

	static void tas_update()
	{
		auto playerController = g_player_controller;

		auto fkey_ctor = [](const wchar_t* str)
		{
			auto k    = SDK::FKey();
			k.KeyName = SDK::UKismetStringLibrary::Conv_StringToName(SDK::FString(str));
			return k;
		};
		static auto fkey_forward = [&]()
		{
			return fkey_ctor(L"Z");
		};
		static auto fkey_right = [&]()
		{
			return fkey_ctor(L"D");
		};
		static auto fkey_left = [&]()
		{
			return fkey_ctor(L"Q");
		};
		static auto fkey_down = [&]()
		{
			return fkey_ctor(L"S");
		};
		static auto fkey_sprint = [&]()
		{
			return fkey_ctor(L"LeftShift");
		};
		static auto fkey_jump = [&]()
		{
			return fkey_ctor(L"SpaceBar");
		};

		while (g_chained_together_freeze_state)
		{
			if (g_chained_together_advance_one_frame)
			{
				break;
			}

			Sleep(0);
		}
		if (g_chained_together_advance_one_frame)
		{
			g_chained_together_advance_one_frame = false;
		}

		if (g_chained_together_record_replay_state)
		{
			ImDrawList* draw_list = ImGui::GetForegroundDrawList();
			static int32_t color  = 0;
			color++;
			color = color % 255;
			draw_list->AddText(ImVec2(ImGui::GetIO().DisplaySize.x / 2.0f, ImGui::GetIO().DisplaySize.y * 0.075f), IM_COL32(color, 255, 255, 255), "Recording");

			replay_entry_t entry;
			entry.m_pressed_forward = playerController->IsInputKeyDown(fkey_forward());
			entry.m_pressed_right   = playerController->IsInputKeyDown(fkey_right());
			entry.m_pressed_left    = playerController->IsInputKeyDown(fkey_left());
			entry.m_pressed_down    = playerController->IsInputKeyDown(fkey_down());

			entry.m_pressed_sprint = playerController->IsInputKeyDown(fkey_sprint());
			entry.m_pressed_jump   = playerController->IsInputKeyDown(fkey_jump());

			entry.m_camera_rotation = playerController->GetControlRotation();

			g_replay_entries.push_back(entry);
		}

		if (g_chained_together_play_replay_state)
		{
			ImDrawList* draw_list = ImGui::GetForegroundDrawList();
			static int32_t color  = 0;
			color++;
			color = color % 255;
			draw_list->AddText(ImVec2(ImGui::GetIO().DisplaySize.x / 2.0f, ImGui::GetIO().DisplaySize.y * 0.075f), IM_COL32(255, color, 255, 255), "Replaying");

			static auto InputKey =
			    gmAddress::scan("4C 8B DC 49 89 5B 08 49 89 6B 10 49 89 73 18 49 89 7B 20 41 56 48 81 "
			                    "EC ? ? ? ? 48 8B 05 ? ? ? ? 41 8B E8 49 89 43 A0 4C 8B F2")
			        .as_func<bool(SDK::APlayerController*, SDK::FKey, SDK::EInputEvent, float, bool)>();


			const auto& entry = g_replay_entries[g_replay_entry_index++];

			InputKey(playerController, fkey_forward(), entry.m_pressed_forward ? SDK::EInputEvent::IE_Pressed : SDK::EInputEvent::IE_Released, 1.0f, false);
			InputKey(playerController, fkey_right(), entry.m_pressed_right ? SDK::EInputEvent::IE_Pressed : SDK::EInputEvent::IE_Released, 1.0f, false);
			InputKey(playerController, fkey_left(), entry.m_pressed_left ? SDK::EInputEvent::IE_Pressed : SDK::EInputEvent::IE_Released, 1.0f, false);
			InputKey(playerController, fkey_down(), entry.m_pressed_down ? SDK::EInputEvent::IE_Pressed : SDK::EInputEvent::IE_Released, 1.0f, false);

			InputKey(playerController, fkey_sprint(), entry.m_pressed_sprint ? SDK::EInputEvent::IE_Pressed : SDK::EInputEvent::IE_Released, 1.0f, false);
			InputKey(playerController, fkey_jump(), entry.m_pressed_jump ? SDK::EInputEvent::IE_Pressed : SDK::EInputEvent::IE_Released, 1.0f, false);

			playerController->SetControlRotation(entry.m_camera_rotation);

			if (g_replay_entry_index >= g_replay_entries.size())
			{
				LOG(INFO) << "Finished replay";
				g_chained_together_play_replay_state = false;
				g_replay_entry_index                 = 0;
			}
		}
	}

	void gui::dx_on_tick()
	{
		if (!g_lua_manager)
		{
			return;
		}

		static bool s_cn_cfg_loaded = false;
		if (!s_cn_cfg_loaded)
		{
			s_cn_cfg_loaded = true;
			load_cn_cfg();
		}

		g_lua_manager->process_file_watcher_queue();

		push_theme_colors();

		g_lua_manager->always_draw_independent_gui();

		if (!m_onboarded->ref<bool>())
		{
			static bool onboarding_open = false;
			if (!onboarding_open)
			{
				toggle(true);
				ImGui::OpenPopup("欢迎使用 Unchained Together");
				onboarding_open = true;
			}

			const auto window_size = ImVec2{600, 400};
			ImGui::SetNextWindowSize(window_size, ImGuiCond_Always);

			RECT rect;
			ImVec2 window_position = ImVec2(640, 360);
			if (GetWindowRect(g_renderer->m_window_handle, &rect))
			{
				float width     = rect.right - rect.left;
				float height    = rect.bottom - rect.top;
				window_position = ImVec2{(width - window_size.x) / 2, (height - window_size.y) / 2};
			}
			ImGui::SetNextWindowPos(window_position, ImGuiCond_Always);

			if (ImGui::BeginPopupModal("欢迎使用 Unchained Together"))
			{
				if (ImGui::Hotkey("打开菜单快捷键", g_gui_toggle))
				{
					g_editing_gui_keybind = true;
				}

				ImGui::TextWrapped("此窗口用于修改打开模组界面的快捷键。"
				                   "graphical interface.");
				ImGui::TextWrapped("完成后请点击「关闭」按钮，之后即可继续操作游戏窗口。"
				                   "with the game window again.");

				if (ImGui::Button("关闭"))
				{
					m_onboarded->ref<bool>() = true;
					save_pref();
					ImGui::CloseCurrentPopup();
				}

				ImGui::EndPopup();
			}
		}

		// ===== 渲染线程只消费游戏主线程快照，不再直接解引用 UE 对象（联机崩溃修复）=====
		// 游戏对象遍历 / SetFlyMode / 传送 / 自由视角全部挪到主线程 snapshot_on_game_thread() 执行
		static game_snapshot_t s_snap{};
		static bool s_snap_valid = false;
		if (snapshot_read(&s_snap))
		{
			s_snap_valid = true;
		}

		// ===== HUD：坐标 / 速度 / FPS =====
		static SDK::FVector s_hud_prev_pos{};
		static double s_hud_prev_time = 0.0;
		if (g_hud_enabled && s_snap_valid && s_snap.pawn_valid)
		{
			const double now = ImGui::GetTime();
			float speed_mps  = 0.f;
			if (s_hud_prev_time > 0.0 && now > s_hud_prev_time)
			{
				const double inv = 1.0 / (now - s_hud_prev_time);
				const double dx  = (s_snap.pawn_translation.X - s_hud_prev_pos.X) * inv;
				const double dy  = (s_snap.pawn_translation.Y - s_hud_prev_pos.Y) * inv;
				const double dz  = (s_snap.pawn_translation.Z - s_hud_prev_pos.Z) * inv;
				speed_mps        = (float)(std::sqrt(dx * dx + dy * dy + dz * dz) / 100.0);
			}
			s_hud_prev_pos  = s_snap.pawn_translation;
			s_hud_prev_time = now;
			static bool s_hud_first = false;
			if (!s_hud_first)
			{
				s_hud_first = true;
				LOG(INFO) << "enh hud: first draw";
			}
			static double s_diag_time = 0.0;
			if (now - s_diag_time > 5.0)
			{
				s_diag_time = now;
				LOG(INFO) << "enh diag: pos=" << s_snap.pawn_translation.X << ", " << s_snap.pawn_translation.Y
				          << ", " << s_snap.pawn_translation.Z;
			}

			char hud[256];
			std::snprintf(hud, sizeof(hud), "X %.0f   Y %.0f   Z %.0f    |    %.1f m/s    |    %.0f FPS",
			              s_snap.pawn_translation.X, s_snap.pawn_translation.Y, s_snap.pawn_translation.Z,
			              speed_mps, ImGui::GetIO().Framerate);
			ImGui::GetForegroundDrawList()->AddText(ImVec2(16, 16), IM_COL32(255, 255, 255, 220), hud);
		}

		// 兔子跳：不调用游戏内部函数，改为注入真实空格键（不碰 UE 对象，留在渲染线程）。
		// 生效时每帧交替：一帧按下空格、一帧松开空格（= 每两帧一次新的“按下瞬间”），
		// 游戏据此在落地时起跳；不生效时确保松开。是否生效由快捷键决定（长按模式/切换模式）。
		// “角色是否就绪”用快照 pawn_valid 判断；角色消失时确保注入的空格已松开，不卡键。
		{
			const uint16_t bh_vk = g_chained_together_perfect_bunny_hotkey.get_vk_value();
			bool bh_active       = false;
			if (bh_vk != 0)
			{
				if (g_chained_together_bunny_hold_mode)
					bh_active = is_key_pressed(bh_vk); // 长按模式：按住快捷键才连跳
				else
					bh_active = g_chained_together_perfect_bunny_state; // 切换模式
			}
			bh_active = bh_active && s_snap_valid && s_snap.pawn_valid;

			if (bh_active)
			{
				// 4帧循环：0按下 -> 1停(保持按下) -> 2松开 -> 3停(保持松开) -> 0...
				// 每次“按下”都是一个新的按下沿，间隔拉开后游戏能稳定识别为新的一次跳跃
				switch (g_bh_phase)
				{
				case 0:
					keybd_event(VK_SPACE, 0, 0, 0); // 按下空格
					g_bh_space_down = true;
					g_bh_phase      = 1;
					break;
				case 1:
					g_bh_phase = 2; // 停一帧，保持按下
					break;
				case 2:
					keybd_event(VK_SPACE, 0, KEYEVENTF_KEYUP, 0); // 松开空格
					g_bh_space_down = false;
					g_bh_phase      = 3;
					break;
				case 3:
				default:
					g_bh_phase = 0; // 停一帧，保持松开，下帧重新按下
					break;
				}

				ImDrawList* draw_list              = ImGui::GetForegroundDrawList();
				static int32_t perfect_bunny_color = 0;
				perfect_bunny_color++;
				perfect_bunny_color = perfect_bunny_color % 255;
				draw_list->AddText(ImVec2(ImGui::GetIO().DisplaySize.x / 2.0f, ImGui::GetIO().DisplaySize.y * 0.075f), IM_COL32(perfect_bunny_color, 255, 255, 255), "完美兔子跳");
			}
			else if (g_bh_space_down)
			{
				keybd_event(VK_SPACE, 0, KEYEVENTF_KEYUP, 0);
				g_bh_space_down = false;
				g_bh_phase      = 0;
			}
		}

		// debug 绘制：hitbox 框线 / debug 球 / 脚底位置（全部来自快照 POD）
		if (s_snap_valid)
		{
			auto draw_list = ImGui::GetBackgroundDrawList();

			if (g_draw_hitbox_proximity_based)
			{
				for (int ai = 0; ai < s_snap.actor_count; ai++)
				{
					const auto& a = s_snap.actors[ai];
					for (int li = 0; li < a.line_count; li++)
					{
						draw_list->AddLine({(float)a.lines[li].a.X, (float)a.lines[li].a.Y},
						                   {(float)a.lines[li].b.X, (float)a.lines[li].b.Y},
						                   IM_COL32(255, 255, 255, 255),
						                   2);
					}
				}
			}

			if (g_draw_g_pawn_hitbox && s_snap.sphere_center_on_screen && s_snap.sphere_pixel_radius > 0)
			{
				draw_list->AddText(ImVec2(ImGui::GetIO().DisplaySize.x / 2.0f, ImGui::GetIO().DisplaySize.y * 0.075f),
				                   s_snap.inside_sphere ? IM_COL32(0, 255, 0, 255) : IM_COL32(255, 0, 0, 255),
				                   s_snap.inside_sphere ? "在球内" : "在球外");
				draw_list->AddCircle({(float)s_snap.sphere_center_screen.X, (float)s_snap.sphere_center_screen.Y},
				                     s_snap.sphere_pixel_radius,
				                     g_draw_pawn_sphere_hitbox_color_final);
			}

			if (g_draw_g_pawn_foot_pos && s_snap.foot_on_screen)
			{
				draw_list->AddCircleFilled({(float)s_snap.foot_screen.X, (float)s_snap.foot_screen.Y},
				                           3.5f,
				                           IM_COL32(255, 255, 255, 255));
			}
		}

		if (m_is_open)
		{
			if (ImGui::BeginMainMenuBar())
			{
				ImGui::SetNextWindowSize({400.0f, 0});
				if (ImGui::BeginMenu("界面"))
				{
					if (ImGui::Checkbox("启动时自动打开菜单", &m_is_open_at_startup->ref<bool>()))
					{
						save_pref();
					}

					if (ImGui::Hotkey("打开菜单快捷键", g_gui_toggle))
					{
						g_editing_gui_keybind = true;
					}

					ImGui::EndMenu();
				}

				if (ImGui::BeginMenu("模组"))
				{
					g_lua_manager->draw_menu_bar_callbacks();

					ImGui::EndMenu();
				}

				if (ImGui::BeginMenu("窗口"))
				{
					for (auto& [mod_guid, windows] : lua::window::is_open)
					{
						if (!g_lua_manager->module_exists(mod_guid))
						{
							continue;
						}

						if (ImGui::BeginMenu(mod_guid.c_str()))
						{
							if (ImGui::Button("全部打开"))
							{
								for (auto& [window_name, is_window_open] : windows)
								{
									is_window_open = true;
								}
								lua::window::serialize();
							}
							ImGui::SameLine();
							if (ImGui::Button("全部关闭"))
							{
								for (auto& [window_name, is_window_open] : windows)
								{
									is_window_open = false;
								}
								lua::window::serialize();
							}

							for (auto& [window_name, is_window_open] : windows)
							{
								if (ImGui::Checkbox(window_name.c_str(), &is_window_open))
								{
									lua::window::serialize();
								}
							}

							ImGui::EndMenu();
						}
					}

					ImGui::EndMenu();
				}

				ImGui::EndMainMenuBar();
			}

			ImGui::SetMouseCursor(g_gui->m_mouse_cursor);

			g_lua_manager->draw_independent_gui();

			/*if (ImGui::Button("Crash it"))
			{
				*(int*)0xDE'AD = 1;
			}*/

			if (1)
			{
				// If the record replay hotkey is binded show the TAS GUI
				if (g_chained_together_record_replay_hotkey.get_vk_value() != 0)
				{
					ImGui::SetNextWindowSize({483, 544}, ImGuiCond_FirstUseEver);
					if (ImGui::Begin("TAS（回放）"))
					{
						if (ImGui::Button("倒回开头"))
						{
							g_replay_entry_index = 0;
						}

						for (size_t i = 0; i < g_replay_entries.size(); i++)
						{
							const auto& entry = g_replay_entries[i];
							ImGui::Text("前 %s | 左 %s | 后 %s | 右 %s | 冲刺 %s | 跳跃 %s | 俯仰 %d | 偏航 %d | "
							            "翻滚 %d",
							            entry.m_pressed_forward ? "Y" : "N",
							            entry.m_pressed_left ? "Y" : "N",
							            entry.m_pressed_down ? "Y" : "N",
							            entry.m_pressed_right ? "Y" : "N",
							            entry.m_pressed_sprint ? "Y" : "N",
							            entry.m_pressed_jump ? "Y" : "N",
							            entry.m_camera_rotation.Pitch,
							            entry.m_camera_rotation.Yaw,
							            entry.m_camera_rotation.Roll);
							if (i != g_replay_entries.size() - 1)
							{
								ImGui::Separator();
							}
						}
					}
					ImGui::End();
				}

				ImVec2 main_win_size{ImGui::GetIO().DisplaySize.x * 0.42f, ImGui::GetIO().DisplaySize.y * 0.72f};
				ImGui::SetNextWindowSize(main_win_size, ImGuiCond_FirstUseEver);
				if (ImGui::Begin("Unchained Together（汉化增强版）"))
				{
					// ===== 全局设置：主菜单 / 大厅 / 游戏内都显示，不依赖关卡角色 =====
					// 顶部状态条：一眼看到当前位置与帧率
					if (s_snap_valid && s_snap.pawn_valid)
						ImGui::TextDisabled("坐标 %.0f, %.0f, %.0f      %.0f FPS",
						                    s_snap.pawn_translation.X, s_snap.pawn_translation.Y, s_snap.pawn_translation.Z,
						                    ImGui::GetIO().Framerate);
					ImGui::Spacing();

					ImGui::SeparatorText("基础");
					ImGui::Checkbox("飞行模式", &g_chained_together_fly_mode_state);
					ImGui::Checkbox("HUD（坐标/速度/FPS）", &g_hud_enabled);

					ImGui::SeparatorText("快捷键");
					ImGui::Hotkey("保存当前位置", g_chained_together_save_current_position);
					ImGui::Hotkey("传送回最近保存点", g_chained_together_tp_to_latest_saved_position, {600, 0});
					ImGui::Hotkey("飞行模式##2", g_chained_together_fly_mode);
					ImGui::Hotkey("完美兔子跳", g_chained_together_perfect_bunny_hotkey);
					ImGui::Checkbox("  按住按键连跳（关闭=按一下开/关）", &g_chained_together_bunny_hold_mode);

					ImGui::SeparatorText("实用功能");
					if (ImGui::CollapsingHeader("快捷槽位（F1-F5 / Shift=传送）"))
					{
						hotkey* slot_hk[5] = {&g_slot_save_hk1, &g_slot_save_hk2, &g_slot_save_hk3, &g_slot_save_hk4, &g_slot_save_hk5};
						for (int si = 0; si < 5; si++)
						{
							ImGui::PushID(si);
							char slot_label[32];
							std::snprintf(slot_label, sizeof(slot_label), "槽位 %d", si + 1);
							ImGui::Hotkey(slot_label, *slot_hk[si]);
							ImGui::SameLine();
							if (g_slot_valid[si])
							{
								if (ImGui::SmallButton("传送"))
									request_teleport(g_slot_pos[si]);
							}
							else
							{
								ImGui::TextDisabled("空");
							}
							ImGui::PopID();
						}
					}

					// ===== 游戏内功能：全部消费游戏主线程快照，渲染线程不再解引用 UE 对象 =====
					if (s_snap_valid && s_snap.pawn_valid)
					{
						const auto& current_pos = s_snap.pawn_translation;

						static auto positions_file_path =
						    g_file_manager.get_project_file("./positions.json").get_path();

						if (s_snap.customgi_valid)
						{
							if (ImGui::Button("解锁翅膀"))
							{
								// 实际执行在游戏主线程（遍历 GObjects 调 SetCollectedWing）
								g_unlock_wings_request = true;
							}

							if (s_snap.gs_game_valid)
							{
								ImGui::Text("游戏内计时：%d", s_snap.gs_game_timer);
							}
						}

						ImGui::SeparatorText("传送");
						if (ImGui::Checkbox("传送时带上队友（房主有效，同点重叠）", &g_teleport_teammates))
						{
							save_cn_cfg();
							LOGF(INFO, "tp teammates checkbox={}", g_teleport_teammates ? 1 : 0);
						}

						// Show the player's current position
						ImGui::Text("玩家坐标：X: %.2f | Y: %.2f | Z: %.2f",
						            current_pos.X,
						            current_pos.Y,
						            current_pos.Z);

						ImGui::SeparatorText("自定义坐标");
						static SDK::FVector3f new_set_position{current_pos.X, current_pos.Y, current_pos.Z};
						ImGui::InputFloat("X", &new_set_position.X);
						ImGui::InputFloat("Y", &new_set_position.Y);
						ImGui::InputFloat("Z", &new_set_position.Z);

						static nlohmann::json json;
						static std::vector<std::string> positionNames;

						if (ImGui::Button("传送到自定义坐标"))
						{
							SDK::FVector pos{new_set_position.X, new_set_position.Y, new_set_position.Z};
							request_teleport(pos);
						}

						ImGui::SeparatorText("JSON 坐标文件");

						// Load JSON file and display named positions
						static std::string selectedPosition;

						static bool load_once = true;
						if (ImGui::Button("从 JSON 文件刷新列表") || load_once)
						{
							load_once = false;
							std::ifstream file(positions_file_path);
							if (file.is_open())
							{
								try
								{
									file >> json;
									positionNames.clear();
									for (auto& el : json["positions"].items())
									{
										positionNames.push_back(el.key());
									}
									std::sort(positionNames.begin(), positionNames.end());
								}
								catch (const std::exception& e)
								{
									LOG(ERROR) << e.what();
								}
							}
						}

						static int currentIndex = 0;
						static bool once        = true;
						if (once && positionNames.size())
						{
							once             = false;
							selectedPosition = positionNames[0];
						}

						if (ImGui::Combo(
						        "所选坐标",
						        &currentIndex,
						        [](void* vec, int idx, const char** out_text)
						        {
							        std::vector<std::string>* vector = reinterpret_cast<std::vector<std::string>*>(vec);
							        if (idx < 0 || idx >= vector->size())
							        {
								        return false;
							        }
							        *out_text = vector->at(idx).c_str();
							        return true;
						        },
						        reinterpret_cast<void*>(&positionNames),
						        positionNames.size()))
						{
							selectedPosition = positionNames[currentIndex];
						}

						if (selectedPosition.size() && ImGui::Button("传送到所选坐标"))
						{
							SDK::FVector teleport_pos = current_pos;
							try
							{
								teleport_pos.X = json["positions"][selectedPosition]["X"];
								teleport_pos.Y = json["positions"][selectedPosition]["Y"];
								teleport_pos.Z = json["positions"][selectedPosition]["Z"];
							}
							catch (const std::exception& e)
							{
								LOG(ERROR) << e.what();
							}

							request_teleport(teleport_pos);
						}

						if (selectedPosition.size() && ImGui::Button("从文件中删除所选坐标"))
						{
							try
							{
								json["positions"].erase(selectedPosition);

								save_to_json_file(positions_file_path,
								                  json,
								                  [&]()
								                  {
									                  std::erase_if(positionNames,
									                                [&](auto& a)
									                                {
										                                return a == selectedPosition;
									                                });
									                  std::sort(positionNames.begin(), positionNames.end());
								                  });
							}
							catch (const std::exception& e)
							{
								LOG(ERROR) << e.what();
							}
						}

						ImGui::Separator();

						static char positionName[128] = "";
						ImGui::InputText("坐标名称", positionName, IM_ARRAYSIZE(positionName));
						if (strlen(positionName) > 0)
						{
							if (ImGui::Button("保存当前位置到 JSON 文件"))
							{
								try
								{
									json["positions"][positionName] = {{"X", current_pos.X},
									                                   {"Y", current_pos.Y},
									                                   {"Z", current_pos.Z}};

									save_to_json_file(positions_file_path,
									                  json,
									                  [&]()
									                  {
										                  positionNames.push_back(positionName);
										                  std::sort(positionNames.begin(), positionNames.end());
									                  });
								}
								catch (const std::exception& e)
								{
									LOG(ERROR) << e.what();
								}
							}
						}
						else
						{
							ImGui::Text("请先输入坐标名称再保存");
						}

											}
				}
				ImGui::End();
			}
		}

		pop_theme_colors();
	}

	void gui::save_default_style()
	{
		memcpy(&m_default_config, &ImGui::GetStyle(), sizeof(ImGuiStyle));
	}

	void gui::restore_default_style() const
	{
		memcpy(&ImGui::GetStyle(), &m_default_config, sizeof(ImGuiStyle));
	}

	void gui::push_theme_colors()
	{
		//auto button_color = ImGui::ColorConvertU32ToFloat4(g_gui->button_color);
		auto button_color = ImGui::ColorConvertU32ToFloat4(2'947'901'213);
		auto button_active_color =
		    ImVec4(button_color.x + 0.33f, button_color.y + 0.33f, button_color.z + 0.33f, button_color.w);
		auto button_hovered_color =
		    ImVec4(button_color.x + 0.15f, button_color.y + 0.15f, button_color.z + 0.15f, button_color.w);
		auto frame_color = ImGui::ColorConvertU32ToFloat4(2'942'518'340);
		auto frame_hovered_color =
		    ImVec4(frame_color.x + 0.14f, frame_color.y + 0.14f, frame_color.z + 0.14f, button_color.w);
		auto frame_active_color =
		    ImVec4(frame_color.x + 0.30f, frame_color.y + 0.30f, frame_color.z + 0.30f, button_color.w);

		//ImGui::PushStyleColor(ImGuiCol_WindowBg, ImGui::ColorConvertU32ToFloat4(g_gui->background_color));
		//ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(g_gui->text_color));
		ImGui::PushStyleColor(ImGuiCol_Button, button_color);
		ImGui::PushStyleColor(ImGuiCol_ButtonHovered, button_hovered_color);
		ImGui::PushStyleColor(ImGuiCol_ButtonActive, button_active_color);
		ImGui::PushStyleColor(ImGuiCol_FrameBg, frame_color);
		ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, frame_hovered_color);
		ImGui::PushStyleColor(ImGuiCol_FrameBgActive, frame_active_color);
	}

	void gui::pop_theme_colors()
	{
		//ImGui::PopStyleColor(8);
		ImGui::PopStyleColor(6);
	}

	static void hook_JumpDetection(SDK::ABP_Character_C* Context, void* TheStack, void* Result)
	{
		big::g_hooking->get_original<hook_JumpDetection>()(Context, TheStack, Result);

		if (Context->Grounded)
		{
			Context->Jump();
		}
	}

	void gui::wndproc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
	{
		if (msg == WM_KEYUP && wparam == g_gui_toggle.get_vk_value())
		{
			// Persist and restore the cursor position between menu instances.
			static POINT cursor_coords{};
			if (g_gui->m_is_open)
			{
				GetCursorPos(&cursor_coords);
			}
			else if (cursor_coords.x + cursor_coords.y != 0)
			{
				SetCursorPos(cursor_coords.x, cursor_coords.y);
			}

			toggle(g_editing_gui_keybind || !m_is_open);
			if (g_editing_gui_keybind)
			{
				g_editing_gui_keybind = false;
			}

			LOG(DEBUG) << "Toggled Modding GUI to: " << (m_is_open ? "visible" : "hidden");
		}

		// 存档：位置取自游戏主线程快照（消息线程不解引用 UE 对象）
		if (msg == WM_KEYUP && wparam == g_chained_together_save_current_position.get_vk_value())
		{
			game_snapshot_t snap;
			if (snapshot_read(&snap) && snap.pawn_valid)
			{
				g_latest_saved_position = snap.pawn_translation;
			}
		}

		// 传送：只发请求，由游戏主线程执行
		if (msg == WM_KEYUP && wparam == g_chained_together_tp_to_latest_saved_position.get_vk_value() && g_latest_saved_position)
		{
			request_teleport(*g_latest_saved_position);
		}

		if (msg == WM_KEYUP && wparam == g_chained_together_fly_mode.get_vk_value())
		{
			// 只切状态；真正应用由每帧逻辑在角色就绪时完成（按键瞬间不在关卡里也不丢键）
			g_chained_together_fly_mode_state = !g_chained_together_fly_mode_state;
		}

		if (msg == WM_KEYUP && wparam == g_chained_together_perfect_bunny_hotkey.get_vk_value())
		{
			// 仅“切换模式”下用快捷键开关；长按模式下这个状态不参与判定
			if (!g_chained_together_bunny_hold_mode)
			{
				g_chained_together_perfect_bunny_state = !g_chained_together_perfect_bunny_state;
			}
		}
		/*if (g_chained_together_perfect_bunny_state && g_pawn)
		{
			static SDK::FString blaaa = SDK::FString(L"SpaceBar");
			auto fkey                 = SDK::FKey();
			fkey.KeyName              = SDK::UKismetStringLibrary::Conv_StringToName(blaaa);

			static auto InputKey =
			    gmAddress::scan("4C 8B DC 49 89 5B 08 49 89 6B 10 49 89 73 18 49 89 7B 20 41 56 48 81 "
			                    "EC ? ? ? ? 48 8B 05 ? ? ? ? 41 8B E8 49 89 43 A0 4C 8B F2")
			        .as_func<bool(SDK::APlayerController*, SDK::FKey, SDK::EInputEvent, float, bool)>();

			if (g_pawn->Grounded)
			{
				InputKey(g_player_controller, fkey, SDK::EInputEvent::IE_Pressed, 1.0f, false);
			}
			else
			{
				InputKey(g_player_controller, fkey, SDK::EInputEvent::IE_Released, 1.0f, false);
			}
		}*/

		if (msg == WM_KEYUP && wparam == g_chained_together_record_replay_hotkey.get_vk_value())
		{
			g_chained_together_record_replay_state = !g_chained_together_record_replay_state;
			LOG(INFO) << "Record Replay: " << g_chained_together_record_replay_state;
		}

		if (msg == WM_KEYUP && wparam == g_chained_together_play_replay_hotkey.get_vk_value())
		{
			g_chained_together_play_replay_state = !g_chained_together_play_replay_state;
			LOG(INFO) << "Play Replay: " << g_chained_together_play_replay_state;
		}

		if (msg == WM_KEYUP && wparam == g_chained_together_clear_replay_hotkey.get_vk_value())
		{
			LOG(INFO) << "Cleared Replay: " << g_replay_entries.size();
			g_replay_entries.clear();
		}
		// 自动存档点：传送到最近记录的安全点
		
		// 快速存档槽：F1-F5 = 保存当前位置；Shift+F1-F5 = 传送回槽位
		if (msg == WM_KEYUP)
		{
			const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
			const uint8_t vks[5] = {g_slot_save_hk1.get_vk_value(),
			                        g_slot_save_hk2.get_vk_value(),
			                        g_slot_save_hk3.get_vk_value(),
			                        g_slot_save_hk4.get_vk_value(),
			                        g_slot_save_hk5.get_vk_value()};
			game_snapshot_t snap;
			const bool snap_ok = snapshot_read(&snap) && snap.pawn_valid;
			for (int i = 0; i < 5; i++)
			{
				if (vks[i] != 0 && wparam == vks[i])
				{
					if (shift)
					{
						if (g_slot_valid[i])
						{
							LOG(INFO) << "enh slot " << (i + 1) << " tp";
							request_teleport(g_slot_pos[i]);
						}
					}
					else if (snap_ok)
					{
						g_slot_pos[i]   = snap.pawn_translation;
						g_slot_valid[i] = true;
						LOG(INFO) << "enh slot " << (i + 1) << " saved";
					}
				}
			}
		}

		// 自由视角：只发请求，由游戏主线程执行（CheatManager 创建 + ToggleDebugCamera）
			}

	// TODO: Cleanup all this
	using ClipCursor_t           = BOOL (*)(const RECT* lpRect);
	ClipCursor_t orig_ClipCursor = nullptr;

	static BOOL hook_ClipCursor(const RECT* lpRect)
	{
		if (!g_gui || !g_gui->is_open())
		{
			return orig_ClipCursor(lpRect);
		}

		return 1;
	}

	// TODO: Cleanup all this
	template<class F>
	bool EachImportFunction(HMODULE module, const char* dllname, const F& f)
	{
		if (module == 0)
		{
			return false;
		}

		size_t ImageBase             = (size_t)module;
		PIMAGE_DOS_HEADER pDosHeader = (PIMAGE_DOS_HEADER)ImageBase;
		if (pDosHeader->e_magic != IMAGE_DOS_SIGNATURE)
		{
			return false;
		}
		PIMAGE_NT_HEADERS pNTHeader = (PIMAGE_NT_HEADERS)(ImageBase + pDosHeader->e_lfanew);

		size_t RVAImports = pNTHeader->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress;
		if (RVAImports == 0)
		{
			return false;
		}

		IMAGE_IMPORT_DESCRIPTOR* pImportDesc = (IMAGE_IMPORT_DESCRIPTOR*)(ImageBase + RVAImports);
		while (pImportDesc->Name != 0)
		{
			if (!dllname || stricmp((const char*)(ImageBase + pImportDesc->Name), dllname) == 0)
			{
				IMAGE_IMPORT_BY_NAME** func_names = (IMAGE_IMPORT_BY_NAME**)(ImageBase + pImportDesc->Characteristics);
				void** import_table               = (void**)(ImageBase + pImportDesc->FirstThunk);
				for (size_t i = 0;; ++i)
				{
					if ((size_t)func_names[i] == 0)
					{
						break;
					}
					const char* funcname = (const char*)(ImageBase + (size_t)func_names[i]->Name);
					f(funcname, import_table[i]);
				}
			}
			++pImportDesc;
		}
		return true;
	}

	// TODO: Cleanup all this
	template<class T>
	static void ForceWrite(T& dst, const T& src)
	{
		DWORD old_flag;
		::VirtualProtect(&dst, sizeof(T), PAGE_EXECUTE_READWRITE, &old_flag);
		dst = src;
		::VirtualProtect(&dst, sizeof(T), old_flag, &old_flag);
	}

	void gui::toggle_mouse() const
	{
		auto& io = ImGui::GetIO();

		if (m_is_open)
		{
			io.MouseDrawCursor  = true;
			io.ConfigFlags     &= ~ImGuiConfigFlags_NoMouse;
			io.ConfigFlags     &= ~ImGuiConfigFlags_NoMouseCursorChange;

			// TODO: Cleanup all this
			static bool first_time = true;
			if (first_time)
			{
				first_time = false;

				if (GetModuleHandleA("user32.dll"))
				{
					orig_ClipCursor = &ClipCursor;

					EachImportFunction(::GetModuleHandleA(0),
					                   "user32.dll",
					                   [](const char* funcname, void*& func)
					                   {
						                   //if (strcmp(funcname, "SetCursorPos") == 0)
						                   if (strcmp(funcname, "ClipCursor") == 0)
						                   {
							                   ForceWrite<void*>(func, hook_ClipCursor);
						                   }
					                   });
				}
				else
				{
					LOG(ERROR) << "no user32 hook setcus";
				}
			}
		}
		else
		{
			io.MouseDrawCursor  = false;
			io.ConfigFlags     |= ImGuiConfigFlags_NoMouse;
			io.ConfigFlags     |= ImGuiConfigFlags_NoMouseCursorChange;
		}
	}

	void gui::init_pref()
	{
		try
		{
			const auto file_name = rom::g_project_name + '-' + rom::g_project_name + '-' + "GUI.cfg";
			m_file_path          = g_file_manager.get_project_folder("config").get_path() / file_name;
			if (std::filesystem::exists(m_file_path))
			{
				m_table = toml::parse_file(m_file_path.c_str());
			}

			auto init_node = [](toml::table& table, toml::node*& node, const char* node_name, bool default_value)
			{
				const auto entry_doesnt_exist = !table.contains(node_name);
				if (entry_doesnt_exist)
				{
					table.insert_or_assign(node_name, default_value);
				}

				node = table.get(node_name);
				if (node == nullptr)
				{
					LOG(ERROR) << "what";
				}

				if (node == nullptr || node->type() != toml::node_type::boolean)
				{
					LOG(WARNING) << "Invalid serialized data. Clearing " << node_name;

					table.insert_or_assign(node_name, default_value);
					node = table.get(node_name);
					if (node == nullptr)
					{
						LOG(ERROR) << "what2";
					}
				}
			};

			constexpr auto is_open_at_startup_name = "is_open_at_startup";
			init_node(m_table, m_is_open_at_startup, is_open_at_startup_name, false);
			constexpr auto onboarded_name = "onboarded";
			init_node(m_table, m_onboarded, onboarded_name, false);

			save_pref();

			toggle(m_is_open_at_startup->ref<bool>());
		}
		catch (const std::exception& e)
		{
			LOG(INFO) << "Failed init hotkeys: " << e.what();

			toggle(false);
		}
	}

	void gui::save_pref() const
	{
		std::ofstream file_stream(m_file_path, std::ios::out | std::ios::trunc);
		if (file_stream.is_open())
		{
			file_stream << m_table;
		}
		else
		{
			LOG(WARNING) << "Failed to save pref.";
		}
	}
} // namespace big
