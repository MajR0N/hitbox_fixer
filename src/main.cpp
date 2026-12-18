#include "precompiled.h"
#include <cmath>

#if defined(__linux__) || defined(__APPLE__)
#define __fastcall
#endif
#include <subhook.h>
cvar_t* sv_unlag;
cvar_t* sv_maxunlag;
cvar_t* sv_unlagpush;
cvar_t hf_hitbox_fix = { "hbf_enabled", "1", FCVAR_SERVER | FCVAR_PROTECTED, 0.0f, NULL };
cvar_t* phf_hitbox_fix;
// 0 = off, 1 = events (sequence latch, first-slot seed), 2 = + periodic per-player gait/interp dump (max 2/s per player)
cvar_t hbf_developer = { "hbf_developer", "0", FCVAR_SERVER, 0.0f, NULL };
cvar_t* phbf_developer;
// entity index (1-based, as printed in the logs) to restrict logging to; 0 = all players
cvar_t hbf_developer_player = { "hbf_developer_player", "0", FCVAR_SERVER, 0.0f, NULL };
cvar_t* phbf_developer_player;

// 1 = standing legs always follow the aim (skip the 5..90 degree "planted" latch); 0 (default) = the client's latch, replayed per viewer frame time.
// Default was 1; a 100 fps client froze its legs while the server tracked them, so the hitboxes led the model on every turn.
cvar_t hbf_gait_track = { "hbf_gait_track", "0", FCVAR_SERVER, 0.0f, NULL };
cvar_t* phbf_gait_track;
// Tuning aid: vertical shift (units) of a standing / ducking player's server pose. Set with hbf_developer 4 until the boxes sit on the model, then report the value.
cvar_t hbf_zoff_stand = { "hbf_zoff_stand", "0", FCVAR_SERVER, 0.0f, NULL };
cvar_t hbf_zoff_duck = { "hbf_zoff_duck", "0", FCVAR_SERVER, 0.0f, NULL };
cvar_t* phbf_zoff_stand;
cvar_t* phbf_zoff_duck;
// "forward right up" shift in units (body frame) of the head / leg hitboxes, see HBF_ApplyBoxOffsets
cvar_t hbf_off_head = { "hbf_off_head", "0 0 0", FCVAR_SERVER, 0.0f, NULL };
cvar_t hbf_off_leg = { "hbf_off_leg", "0 0 0", FCVAR_SERVER, 0.0f, NULL };
cvar_t* phbf_off_head;
cvar_t* phbf_off_leg;
// Degrees of torso twist at which standing legs start to follow. Tuned live on a real client: measured on the live server: above this value the model leads, below it the hitbox leads (the code's 90 plus our ~8 deg of yaw lag).
// Server legs turning before the model's = raise it, after = lower it.
cvar_t hbf_gait_thresh = { "hbf_gait_thresh", "97.0805597", FCVAR_SERVER, 0.0f, NULL };
cvar_t* phbf_gait_thresh;
// How fast standing legs turn: fast = while following (client: 3.5), slow = while planted (client: 0.05). Bigger = legs catch up sooner.
cvar_t hbf_gait_fast = { "hbf_gait_fast", "3.5", FCVAR_SERVER, 0.0f, NULL };
cvar_t hbf_gait_slow = { "hbf_gait_slow", "0.05", FCVAR_SERVER, 0.0f, NULL };
cvar_t* phbf_gait_fast;
cvar_t* phbf_gait_slow;
// 1 (default) = a crouching target's legs always follow the torso (no planted phase); 0 = same latch as standing. Seen on a real client: the latch ruins crouch hitboxes.
cvar_t hbf_gait_duck = { "hbf_gait_duck", "1", FCVAR_SERVER, 0.0f, NULL };
cvar_t* phbf_gait_duck;
// 1 (default) = a target that was moving starts "following" when it stops (legs catch up to the view); 0 = keeps the latch it had before moving. Seen on a real client after strafing.
cvar_t hbf_gait_move = { "hbf_gait_move", "1", FCVAR_SERVER, 0.0f, NULL };
cvar_t* phbf_gait_move;
// 2 = same, shifted back per move by the time of the moves that follow it in the packet. 1 = experimental: pose of a shot is taken at the engine's own rewind time (acked packet time - max(lerp, update interval)), interpolated between the two packets around it; 0 = pose of the acked packet
cvar_t hbf_unlag_pose = { "hbf_unlag_pose", "0", FCVAR_SERVER, 0.0f, NULL };
cvar_t* phbf_unlag_pose;
double g_svNow; // server time at the end of the move packet being run: StartFrame time + this and next frame, see HBF_PoseAtUnlagTime
cvar_t* r_cachestudio; // ReHLDS hull cache, see StartFramePost
char g_ExecConfigCmd[MAX_PATH];
std::unique_ptr<players_api> api;
GameType_e g_eGameType;
const char CFG_FILE[] = "hbf.cfg";
extern server_studio_api_t IEngineStudio;
extern studiohdr_t* g_pstudiohdr;
extern float(*g_pRotationMatrix)[3][4];
extern float(*g_pBoneTransform)[128][3][4];
extern void CS_StudioProcessParams(int player, player_anim_params_s& params);
void ProcessAnimParams(int id, int host_id, player_anim_params_s& params, player_anim_params_s& prev_params, entity_state_s* state);
sv_blending_interface_s** orig_ppinterface;
sv_blending_interface_s orig_interface;
// Resource counts
#define MAX_MODEL_INDEX_BITS		9	// sent as a short
#define MAX_MODELS			(1<<MAX_MODEL_INDEX_BITS)
qboolean nofind = false;
typedef int(*SV_BLENDING_INTERFACE_FUNC)(int, struct sv_blending_interface_s**, struct server_studio_api_s*, float*, float*);

// How many data slots to use when in multiplayer (must be power of 2)
#define MULTIPLAYER_BACKUP			64
constexpr int SV_UPDATE_BACKUP = MULTIPLAYER_BACKUP;
constexpr int SV_UPDATE_MASK = (SV_UPDATE_BACKUP - 1);

struct player_anim_params_hist_s
{
	player_anim_params_s hist[MULTIPLAYER_BACKUP][MAX_CLIENTS];
};
uint32_t ServerFrameId;
player_anim_params_hist_s player_params_history[MAX_CLIENTS+1]{};
player_anim_params_s g_lastSeen[MAX_CLIENTS + 1][MAX_CLIENTS]{}; // [viewer][target]: newest state written, see AddToFullPackPost
player_anim_params_s player_params[MAX_CLIENTS + 1]{}; // last = scratch slot for non-player bone setup

subhook_t Server_GetBlendingInterfaceHook{};

subhook_t GetProcAddressHook{};
subhook_t dlsymHook{};
//#define DEBUG
#ifdef DEBUG

cvar_t hbf_timescale = { "hbf_timescale", "1", FCVAR_SERVER | FCVAR_PROTECTED, 0.0f, NULL };
cvar_t* phbf_timescale;
bool TestingHitboxes = false;
uintptr_t TestingSequence;
float(g_pRotationMatrixCopy)[3][4];
float(g_pBoneTransformCopy)[128][3][4];
#endif
void (PutInServer)(edict_t* pEntity)
{
	if (!pEntity)
	{
		RETURN_META(MRES_IGNORED);
	}
	auto host_id = ENTINDEX(pEntity);
	memset(&player_params_history[host_id], 0, sizeof(player_params_history[host_id]));
	memset(g_lastSeen[host_id], 0, sizeof(g_lastSeen[host_id]));
	RETURN_META(MRES_IGNORED);
}

void UTIL_ServerPrint(const char* fmt, ...)
{
	va_list argptr;
	char string[1024];

	va_start(argptr, fmt);
	vsprintf(string, fmt, argptr);
	va_end(argptr);

	SERVER_PRINT(string);
}

// id = 0-based player index; logs print id+1 (entity index), which is what hbf_developer_player takes
bool HBF_Dev(int lvl, int id)
{
	return phbf_developer && phbf_developer->value >= lvl &&
		(!phbf_developer_player || phbf_developer_player->value == 0.0f || phbf_developer_player->value == id + 1);
}
#define HBF_LOG(lvl, id, fmt, ...) do { if (HBF_Dev(lvl, id)) UTIL_ServerPrint("[HBF] p%d " fmt "\n", (id) + 1, ##__VA_ARGS__); } while (0)

// called from the bone setup: a NaN/inf matrix can be "hit" visually but never takes damage
void HBF_CheckBones(int player, const int* chain, int n)
{
	static double next[MAX_CLIENTS];
	if (player < 0 || player >= MAX_CLIENTS || !HBF_Dev(1, player) || gpGlobals->time < next[player])
		return;
	for (int k = 0; k < n; k++)
		for (int r = 0; r < 3; r++)
			for (int c = 0; c < 4; c++)
				if (!std::isfinite((*g_pBoneTransform)[chain[k]][r][c]))
				{
					next[player] = gpGlobals->time + 1.0;
					HBF_LOG(1, player, "NaN/inf in bone %d matrix (seq %d gait %d)", chain[k], player_params[player].sequence, player_params[player].gaitsequence);
					return;
				}
}

// level 3: every 0.1s send ONE target's hitboxes to the viewer as TE_BEAMPOINTS "bones": the target nearest the crosshair,
// or the one picked with hbf_developer_player. One beam per hitbox along its longest axis, thickness = its cross-section, head red.
// The pose is the one a shot tests (last frame the viewer acknowledged), so a moving target's model runs ahead of the lines by about the ping.
// If "Enemy:" shows with the crosshair on the model, the real hitbox is there whatever the lines say. hbf_developer 4 adds two edges of each true-size rotated box. A shot that registers outside them is a real desync.
// ponytail: a thick line instead of the 12-edge OBB wireframe (~6KB per refresh over the reliable channel); the box's orientation is still exact, only the cross-section is a round-ish ribbon.
extern studiohdr_t* g_pstudiohdr;
edict_t* g_hbfShooter; // set in PlayerPreThink, cleared in PlayerPostThinkPost
bool g_hbfDrawNow; // true only around the forced bone setup in PlayerPreThinkPre

// ReHLDS traces a player without a shield (gamestate 1) as "every hitbox but the last, box 20 skipped": right only for the stock 21-box layout.
// Any other layout loses a real limb box (65 of 255 models on this server) and tests an unfilled hull slot. gamestate != 1 = every box is tested.
// ponytail: only inside the shooter's own think window (Pre -> PostThinkPost); traces made outside it (StartFrame AI) still skip.
static uint32_t g_gsMask;
static void HBF_ShieldSkip(bool off)
{
	for (int t = 0; t < api->GetMaxClients(); t++)
	{
		auto tc = api->GetClient(t);
		if (!off)
		{
			if (g_gsMask & (1u << t))
				tc->edict->v.gamestate = 1;
		}
		else if (tc->active && tc->edict->v.gamestate == 1 && tc->edict->v.modelindex)
		{
			auto h = (studiohdr_t*)GET_MODEL_PTR(tc->edict);
			if (h && h->numhitboxes != 21)
			{
				tc->edict->v.gamestate = 2;
				g_gsMask |= 1u << t;
			}
		}
	}
	if (!off)
		g_gsMask = 0;
}
void HBF_DrawHitboxes(int player, int bonesComputed)
{
	static double next[MAX_CLIENTS];
	static int spr;
	if (player < 0 || player >= MAX_CLIENTS || !g_hbfDrawNow || !g_hbfShooter || nofind || (g_hbfShooter->v.flags & FL_FAKECLIENT) ||
		!HBF_Dev(3, player) || gpGlobals->time < next[player] || !g_pstudiohdr || bonesComputed != g_pstudiohdr->numbones)
		return; // bonesComputed != numbones: partial chain, other bones are stale
	if (!spr && !(spr = g_engfuncs.pfnModelIndex("sprites/laserbeam.spr"))) // precached by ReGameDLL
		return;
	const bool l4 = phbf_developer->value >= 4;
	next[player] = gpGlobals->time + (l4 ? 0.1 : 0.05); // level 3: 20Hz + 0.1s life = lines never older than 0.1s, so a moving target doesn't drag them behind; level 4 sends 7x the data, stays 10Hz
	auto hb =(const mstudiobbox_t*)((const byte*)g_pstudiohdr + g_pstudiohdr->hitboxindex);
	for (int i = 0; i < g_pstudiohdr->numhitboxes; i++)
	{
		if (hb[i].bone < 0 || hb[i].bone >= g_pstudiohdr->numbones)
			continue;
		const float(*m)[4] = (*g_pBoneTransform)[hb[i].bone];
		float ext[3], mid[3];
		int ax = 0;
		for (int a = 0; a < 3; a++)
		{
			ext[a] = hb[i].bbmax[a] - hb[i].bbmin[a];
			mid[a] = (hb[i].bbmax[a] + hb[i].bbmin[a]) * 0.5f;
			if (ext[a] > ext[ax]) ax = a;
		}
		float thick = (ext[0] + ext[1] + ext[2] - ext[ax]) * 0.5f; // half the mean of the two other sides: a thin core, so a hit outside it is a clear miss of the hitbox centre line
		bool head = hb[i].group == 1;
		// one beam along the longest axis; ob/oc pick the other two coordinates: -1 = min, 1 = max, 0 = middle
		auto edge = [&](int ob, int oc, int width, int r, int g, int bl)
		{
			int b = (ax + 1) % 3, c = (ax + 2) % 3;
			g_engfuncs.pfnMessageBegin(MSG_ONE, SVC_TEMPENTITY, nullptr, g_hbfShooter); // reliable: never dropped -> no blinking
			g_engfuncs.pfnWriteByte(TE_BEAMPOINTS);
			for (int e = 0; e < 2; e++)
			{
				float p[3];
				p[ax] = e ? hb[i].bbmax[ax] : hb[i].bbmin[ax];
				p[b] = ob < 0 ? hb[i].bbmin[b] : ob > 0 ? hb[i].bbmax[b] : mid[b];
				p[c] = oc < 0 ? hb[i].bbmin[c] : oc > 0 ? hb[i].bbmax[c] : mid[c];
				for (int a = 0; a < 3; a++)
					g_engfuncs.pfnWriteCoord(m[a][0] * p[0] + m[a][1] * p[1] + m[a][2] * p[2] + m[a][3]);
			}
			g_engfuncs.pfnWriteShort(spr);
			g_engfuncs.pfnWriteByte(0); g_engfuncs.pfnWriteByte(0); // start frame, framerate
			g_engfuncs.pfnWriteByte(l4 ? 2 : 1); // life, 0.1s units: >= refresh interval, the next batch replaces it
			g_engfuncs.pfnWriteByte(width); // 0.1 unit
			g_engfuncs.pfnWriteByte(0); // noise
			g_engfuncs.pfnWriteByte(r); g_engfuncs.pfnWriteByte(g); g_engfuncs.pfnWriteByte(bl);
			g_engfuncs.pfnWriteByte(200); g_engfuncs.pfnWriteByte(0); // brightness, scroll speed
			g_engfuncs.pfnMessageEnd();
		};
		edge(0, 0, (int)clamp<float>(thick * 5.f, 1.f, 255.f), head ? 255 : 0, head ? 0 : 255, 0); // centre line
		if (phbf_developer->value >= 4) // level 4: two opposite edges of the real (rotated, true-size) box, yellow; ~3x the data of level 3
		{
			edge(-1, -1, 3, 255, 255, 0);
			edge(1, 1, 3, 255, 255, 0);
		}
	}
}

void VectorMA(const vec_t* veca, float scale, const vec_t* vecm, vec_t* out)
{
	out[0] = scale * vecm[0] + veca[0];
	out[1] = scale * vecm[1] + veca[1];
	out[2] = scale * vecm[2] + veca[2];
}
#ifdef DEBUG
void TestFunc(uint32_t host_id, float t, float frac, uintptr_t sequence)
{
	auto _host_client = api->GetClient(host_id);
	for (int i = 0; i < api->GetMaxClients(); i++)
	{
		auto cl = api->GetClient(i);
		player_params[i] = player_params_history[host_id].hist[SV_UPDATE_MASK & sequence][i];
		if (cl == _host_client || !cl->active)
			continue;

		auto model = api->GetModel(cl->edict->v.modelindex);
		CS_StudioSetupBones(
			model,
			cl->edict->v.frame,
			cl->edict->v.sequence,
			cl->edict->v.angles,
			cl->edict->v.origin,
			cl->edict->v.controller,
			cl->edict->v.blending,
			-1,
			cl->edict);
		memcpy(&g_pRotationMatrixCopy, g_pRotationMatrix, sizeof(g_pRotationMatrixCopy));
		memcpy(&g_pBoneTransformCopy, g_pBoneTransform, sizeof(g_pBoneTransformCopy));
	}
}
#endif
void (StartFramePost)()
{
	g_svNow = gpGlobals->time + 2.0 * gpGlobals->frametime; // ponytail: assumes the next frame lasts like this one; a few ms of error
	// The engine caches hitbox hulls keyed on the edict's origin/angles/sequence/frame/blending, not on our pose (gait, acked frame, per viewer):
	// a still target keeps the first pose computed for ANY shooter. Re-asserted every frame in case a config turns it back on.
	if (!r_cachestudio)
		r_cachestudio = g_engfuncs.pfnCVarGetPointer("r_cachestudio");
	static bool said;
	if (!said && (said = true))
		UTIL_ServerPrint("[HBF] build " __DATE__ " " __TIME__ " | r_cachestudio %s | sv_maxupdaterate %.0f sv_minupdaterate %.0f sv_maxunlag %.2f\n",
			r_cachestudio ? "found: forced to 0" : "NOT FOUND: engine hull cache stays ON, shots test stale poses",
			g_engfuncs.pfnCVarGetFloat("sv_maxupdaterate"), g_engfuncs.pfnCVarGetFloat("sv_minupdaterate"), g_engfuncs.pfnCVarGetFloat("sv_maxunlag"));
	if (r_cachestudio && r_cachestudio->value != 0.0f)
		g_engfuncs.pfnCvar_DirectSet(r_cachestudio, "0");
	if (g_gsMask)
		HBF_ShieldSkip(false); // a think window that never reached PostThinkPost
	auto maxclients = api->GetMaxClients();
	ServerFrameId++;
	for (int id = 1; id <= maxclients; id++)
	{
		auto cl = api->GetClient(id-1);
		if (!cl || !cl->active)
			continue;

		entity_state_t state;
		state.number = id;
		state.sequence = cl->edict->v.sequence;
		state.gaitsequence = cl->edict->v.gaitsequence;
		state.frame = cl->edict->v.frame;
		state.angles = cl->edict->v.angles;
		state.origin = cl->edict->v.origin;
		state.animtime = cl->edict->v.animtime;
		state.framerate = cl->edict->v.framerate;
		state.controller[0] = cl->edict->v.controller[0];
		state.controller[1] = cl->edict->v.controller[1];
		state.controller[2] = cl->edict->v.controller[2];
		state.controller[3] = cl->edict->v.controller[3];
		state.blending[0] = cl->edict->v.blending[0];
		state.blending[1] = cl->edict->v.blending[1];
		ProcessAnimParams(id-1, 0,
			player_params_history[0].hist[SV_UPDATE_MASK & (ServerFrameId)][id-1],
			player_params_history[0].hist[SV_UPDATE_MASK & (ServerFrameId - 1)][id-1],
			&state);

		size_t frame_index = SV_UPDATE_MASK & (ServerFrameId);
		player_params[id - 1] = player_params_history[0].hist[frame_index][id - 1];
	}	
	RETURN_META(MRES_IGNORED);
}
// hbf_unlag_pose 1: same rewind time the engine uses for the target origin (SV_GetUnlagTargetTime), but on the per-viewer pose history.
// ponytail: engine time is per packet, not per move; per-move needs the move's offset inside the packet.
static void HBF_PoseAtUnlagTime(client_t* hc, int host_id, int target, size_t ackidx)
{
	auto& ack = player_params_history[host_id].hist[ackidx][target];
	player_params[target] = ack;
	double lerp = clamp<float>(hc->lastcmd.lerp_msec * 0.001f, 0.0f, 0.1f);
	double interp = hc->next_messageinterval > lerp ? hc->next_messageinterval : lerp;
	// engine: realtime - latency - interp, with latency = ack ping - half the last move; pose entries sit at senttime - lerp
	double want = hc->frames[ackidx].senttime + hc->lastcmd.msec * 0.0005 - interp + lerp;
	// engine: svtimebase(start of packet) = now - sum(msec of the packet), advanced per move, so now - svtimebase = msec of the moves still to run
	if (phbf_unlag_pose->value >= 2.0f)
		want -= clamp<double>(g_svNow - hc->svtimebase, 0.0, 0.1);
	int newer = -1, older = -1;
	for (int i = 1; i < SV_UPDATE_BACKUP - 1; i++)
	{
		int idx = (hc->netchan.outgoing_sequence - i) & SV_UPDATE_MASK;
		if (player_params_history[host_id].hist[idx][target].m_clTime == 0.0f)
			return; // gap in the history: keep the acked pose
		if (hc->frames[idx].senttime <= want)
		{
			older = idx;
			if (newer < 0)
				newer = idx;
			break;
		}
		newer = idx;
	}
	if (older < 0)
		return;
	auto& po = player_params_history[host_id].hist[older][target];
	auto& pn = player_params_history[host_id].hist[newer][target];
	double span = hc->frames[newer].senttime - hc->frames[older].senttime;
	float f = span > 0.0 ? clamp<float>((want - hc->frames[older].senttime) / span, 0.0f, 1.0f) : 1.0f;
	player_params[target] = f >= 0.5f ? pn : po;
	if ((pn.final_origin - po.final_origin).Length() < 128.0f) // engine: more than 128 on an axis is a teleport, do not blend
		player_params[target].final_origin = po.final_origin + (pn.final_origin - po.final_origin) * f;
}

void (PlayerPreThinkPre)(edict_t* pEntity)
{
	auto host_id = ENTINDEX(pEntity);
	auto _host_client = api->GetClient(host_id-1);
	client_t* cl;
	float cl_interptime = 0.f;
	entity_state_t* state;
	sv_adjusted_positions_t* pos;
	int i;
	client_frame_t* frame;
	vec3_t origin;
	vec3_t delta;
	float realtime = g_engfuncs.pfnTime();
	double targettime; // FP precision fix
	vec3_t angles;
	vec3_t mins;
	vec3_t maxs;

	nofind = 1;
	g_hbfShooter = pEntity;
	HBF_ShieldSkip(true);
	if (_host_client->fakeclient)
	{
		nofind = 0; // bots have no acked frames to rewind to: fixed bones at the current server pose, not vanilla
		RETURN_META(MRES_IGNORED);
	}

	if (!MDLL_AllowLagCompensation() || sv_unlag->value == 0.0f || !_host_client->lw || !_host_client->lc)
	{
		RETURN_META(MRES_IGNORED);
	}

	if (api->GetMaxClients() <= 1 || !_host_client->active)
		RETURN_META(MRES_IGNORED);

	nofind = 0;

	size_t frame_index = SV_UPDATE_MASK & (_host_client->netchan.incoming_acknowledged);
	frame = &_host_client->frames[frame_index];

	for (i = 0; i < frame->entities.num_entities; i++)
	{
		state = &frame->entities.entities[i];

		if (state->number <= 0)
			continue;

		if (state->number > api->GetMaxClients())
			break; // players are always in the beginning of the list, no need to look more


		cl = api->GetClient(state->number - 1);
		if (cl == _host_client || !cl->active)
			continue;

		if (phbf_unlag_pose && phbf_unlag_pose->value)
			HBF_PoseAtUnlagTime(_host_client, host_id, state->number - 1, frame_index);
		else
			player_params[state->number - 1] = player_params_history[host_id].hist[frame_index][state->number - 1];		
#ifdef DEBUG
		static bool Init = false;
		if (!Init)
		{
			Init = true;
			//UTIL_ServerPrint("\n\n\nDEBUG AT %p | %p \n\n\n", &g_pRotationMatrixCopy, &g_pBoneTransformCopy);
			g_engfuncs.pfnClientCommand(pEntity, "hbdeb_test_rot_matrix %x \n", &g_pRotationMatrixCopy);
			g_engfuncs.pfnClientCommand(pEntity, "hbdeb_test_transform %x \n", &g_pBoneTransformCopy);
			g_engfuncs.pfnClientCommand(pEntity, "hbdeb_test_hitboxes %x \n", &TestingHitboxes);
			g_engfuncs.pfnClientCommand(pEntity, "hbdeb_test_sequence %x \n", (uintptr_t)TestFunc);
			g_engfuncs.pfnClientCommand(pEntity, "r_drawentities 6 \n", &TestingHitboxes);
			g_engfuncs.pfnAddServerCommand("test_hb", [] {
				TestingHitboxes = !TestingHitboxes;
				});
		}
#if 0
		if (i == 1 && cl->edict->v.modelindex)
		{
			auto model = api->GetModel(cl->edict->v.modelindex);
		
			CS_StudioSetupBones(
				model,
				cl->edict->v.frame,
				cl->edict->v.sequence,
				cl->edict->v.angles,
				cl->edict->v.origin,
				cl->edict->v.controller,
				cl->edict->v.blending,
				-1,
				cl->edict);

		}
#endif
#endif
	}

	// level 3: acked-frame (shot) pose for the target nearest the crosshair; see HBF_DrawHitboxes
	if (!nofind && phbf_developer && phbf_developer->value >= 3)
	{
		Vector fwd, eye = pEntity->v.origin + pEntity->v.view_ofs;
		g_engfuncs.pfnAngleVectors(pEntity->v.v_angle, fwd, nullptr, nullptr);
		int best = -1;
		float bestdot = 0.5f; // ~60 degrees
		for (int t = 0; t < api->GetMaxClients(); t++)
		{
			auto tc = api->GetClient(t);
			if (tc == _host_client || !tc->active || !tc->edict->v.modelindex || !HBF_Dev(3, t))
				continue;
			Vector d = tc->edict->v.origin - eye;
			float len = d.Length();
			float dot = len > 1.0f ? (d.x * fwd.x + d.y * fwd.y + d.z * fwd.z) / len : 1.0f;
			if (dot > bestdot)
			{
				best = t;
				bestdot = dot;
			}
		}
		if (best >= 0 && player_params[best].m_clTime != 0.0f) // player_params[] already holds the acked-frame pose set above = exactly what a shot tests
		{
			auto tc = api->GetClient(best);
			g_hbfDrawNow = true;
			CS_StudioSetupBones(api->GetModel(tc->edict->v.modelindex), 0, 0, tc->edict->v.angles, tc->edict->v.origin, tc->edict->v.controller, tc->edict->v.blending, -1, tc->edict);
			g_hbfDrawNow = false;
		}
	}
	RETURN_META(MRES_IGNORED);
}


float g_gaitStep; // viewer frame time in s (0 = use the packet interval); set by ProcessAnimParams
void StudioEstimateGait(player_anim_params_s& params)
{
	float dt;
	Vector est_velocity;

	dt = params.m_clTime - params.m_clOldTime;

	if (dt < 0)
		dt = 0;

	else if (dt > 1.0)
		dt = 1;

	if (dt == 0)
	{
		params.m_flGaitMovement = 0;
		return;
	}

	est_velocity = params.final_origin - params.m_prevgaitorigin;
	params.m_prevgaitorigin = params.final_origin;

	params.m_flGaitMovement = est_velocity.Length();
	
	if (dt <= 0 || params.m_flGaitMovement / dt < 5)
	{
		params.m_flGaitMovement = 0;

		est_velocity.x = 0;
		est_velocity.y = 0;
	}

	float flYaw = params.final_angles.y - params.gaityaw;


	if (params.sequence > 100) {
		params.gaityaw += flYaw;
		return;
	}
	if (!est_velocity.x && !est_velocity.y)
	{
		// The client runs this once per RENDER frame, a deadband (|diff|<0.1) and a latch (modifier 0.05 below 5 deg, 3.5 above 90) make the
		// result depend on the frame dt: legs freeze at 100fps, keep tracking at 500fps. Replay the packet interval in the viewer's frame steps.
		bool sub = dt < 0.25f && g_gaitStep > 0;
		int n = sub ? clamp<int>((int)(dt / g_gaitStep + 0.5f), 1, 100) : 1;
		float sdt = sub ? g_gaitStep : dt;
		for (int k = 0; k < n; k++)
		{
			flYaw = params.final_angles.y - params.gaityaw;
			float flYawDiff = flYaw - (int)(flYaw / 360) * 360;

			if (flYawDiff > 180)
				flYawDiff -= 360;

			if (flYawDiff < -180)
				flYawDiff += 360;

			flYaw = fmod(flYaw, 360.0);

			if (flYaw < -180)
				flYaw += 360;

			else if (flYaw > 180)
				flYaw -= 360;

			if (flYaw > -5.0 && flYaw < 5.0)
				params.m_flYawModifier = phbf_gait_slow->value;

			if (flYaw < -phbf_gait_thresh->value || flYaw > phbf_gait_thresh->value)
				params.m_flYawModifier = phbf_gait_fast->value;

			if ((phbf_gait_track && phbf_gait_track->value) || (phbf_gait_duck->value && params.gaitsequence == 2)) // gaitsequence 2 = crouch idle
				params.m_flYawModifier = phbf_gait_fast->value;

			if (dt < 0.25)
				flYawDiff *= sdt * params.m_flYawModifier;
			else
				flYawDiff *= dt;

			if (fabsf(flYawDiff) < 0.1f)
				flYawDiff = 0;

			params.gaityaw += flYawDiff;
			params.gaityaw = params.gaityaw - (int)(params.gaityaw / 360) * 360;
		}
		params.m_flGaitMovement = 0;
	}
	else
	{
		params.gaityaw = (atan2(est_velocity.y, est_velocity.x) * (180 / M_PI));
		if (phbf_gait_move->value) // after moving the legs turn to the view when the target stops: a strafe leaves ~90 deg, below hbf_gait_thresh, so the latch alone keeps them planted
			params.m_flYawModifier = phbf_gait_fast->value;

		if (params.gaityaw > 180)
			params.gaityaw = 180;

		if (params.gaityaw < -180)
			params.gaityaw = -180;
	}
}

void StudioPlayerBlend(int* pBlend, float* pPitch)
{
	// calc up/down pointing
	float range = float(int64(*pPitch * 3.0f));

	*pBlend = range;

	if (range <= -45.0f)
	{
		*pBlend = 255;
		*pPitch = 0;
	}
	else if (range >= 45.0f)
	{
		*pBlend = 0;
		*pPitch = 0;
	}
	else
	{
		*pBlend = int64((45.0f - range) * (255.0f / 90.0f));
		*pPitch = 0;
	}
}

void CalculatePitchBlend(player_anim_params_s& params)
{
	int iBlend;

	StudioPlayerBlend(&iBlend, &params.final_angles.x);


	params.prevangles.x = params.final_angles.x;
	params.blending[1] = iBlend;
	params.prevblending[1] = params.blending[1];

}

void CalculateYawBlend(player_anim_params_s& params)
{
	StudioEstimateGait(params);

	// calc side to side turning
	float flYaw = fmod(params.final_angles[1] - params.gaityaw, 360.0f);

	if (flYaw < -180)
		flYaw += 360;

	else if (flYaw > 180)
		flYaw -= 360;

	if (params.m_flGaitMovement)
	{
		float maxyaw = 120.0;
		if (flYaw > maxyaw)
		{
			params.gaityaw -= 180;
			params.m_flGaitMovement = -params.m_flGaitMovement;
			flYaw -= 180;
		}
		else if (flYaw < -maxyaw)
		{
			params.gaityaw += 180;
			params.m_flGaitMovement = -params.m_flGaitMovement;
			flYaw += 180;
		}
	}

	float blend_yaw = (flYaw / 90.0) * 128.0 + 127.0;
	blend_yaw = clamp<float>(blend_yaw, 0.0f, 255.0f);
	blend_yaw = 255.0 - blend_yaw;

	params.blending[0] = (int)(blend_yaw);
	params.prevblending[0] = params.blending[0];
	params.final_angles[1] = params.gaityaw;

	if (params.final_angles[1] < 0)
		params.final_angles[1] += 360;

	params.prevangles[1] = params.final_angles[1];
	params.final_angles[2] = 0; // server pose is yaw-only: a client-controlled roll must not tilt the hitboxes
}

/*
====================
StudioPlayerBlend
====================
*/
void HL_StudioPlayerBlend(mstudioseqdesc_t* pseqdesc, int* pBlend, float* pPitch)
{
	// calc up/down pointing
	*pBlend = (*pPitch * 3.0f);

	if (*pBlend < pseqdesc->blendstart[0])
	{
		*pPitch -= pseqdesc->blendstart[0] / 3.0f;
		*pBlend = 0;
	}
	else if (*pBlend > pseqdesc->blendend[0])
	{
		*pPitch -= pseqdesc->blendend[0] / 3.0f;
		*pBlend = 255;
	}
	else
	{
		if (pseqdesc->blendend[0] - pseqdesc->blendstart[0] < 0.1f) // catch qc error
			*pBlend = 127;
		else *pBlend = 255 * (*pBlend - pseqdesc->blendstart[0]) / (pseqdesc->blendend[0] - pseqdesc->blendstart[0]);
		*pPitch = 0.0f;
	}
}

/*
====================
StudioEstimateGait
====================
*/
void HL_StudioEstimateGait(player_anim_params_s& params)
{
	vec3_t	est_velocity;
	float dt = params.m_clTime - params.m_clOldTime;

	if (dt < 0.0)
		dt = 0;

	else if (dt > 1.0)
		dt = 1;


	VectorSubtract(params.final_origin, params.m_prevgaitorigin, est_velocity);
	VectorCopy(params.final_origin, params.m_prevgaitorigin);
	params.m_flGaitMovement = (est_velocity).Length();

	if (dt <= 0.0f || params.m_flGaitMovement / dt < 5.0f)
	{
		params.m_flGaitMovement = 0.0f;
		est_velocity[0] = 0.0f;
		est_velocity[1] = 0.0f;
	}

	if (est_velocity[1] == 0.0f && est_velocity[0] == 0.0f)
	{
		float	flYawDiff = params.final_angles[1] - params.gaityaw;

		flYawDiff = flYawDiff - (int)(flYawDiff / 360) * 360;
		if (flYawDiff > 180.0f) flYawDiff -= 360.0f;
		if (flYawDiff < -180.0f) flYawDiff += 360.0f;

		if (dt < 0.25f)
			flYawDiff *= dt * 4.0f;
		else flYawDiff *= dt;

		params.gaityaw += flYawDiff;
		params.gaityaw = params.gaityaw - (int)(params.gaityaw / 360) * 360;

		params.m_flGaitMovement = 0.0f;
	}
	else
	{
		params.gaityaw = (atan2(est_velocity[1], est_velocity[0]) * 180 / M_PI);
		if (params.gaityaw > 180.0f) params.gaityaw = 180.0f;
		if (params.gaityaw < -180.0f) params.gaityaw = -180.0f;
	}

}

/*
====================
StudioProcessGait
====================
*/
void HL_StudioProcessGait(player_anim_params_s& params)
{
	mstudioseqdesc_t* pseqdesc;
	int		iBlend{};
	float		flYaw; // view direction relative to movement

	auto ent = INDEXENT(params.playerId);
	if (!ent)
	{
		return;
	}


	g_pstudiohdr = (studiohdr_t*)GET_MODEL_PTR(ent);

	if (!g_pstudiohdr)
		return;

	pseqdesc = (mstudioseqdesc_t*)((byte*)g_pstudiohdr + g_pstudiohdr->seqindex) + params.sequence;

	if (params.sequence >= g_pstudiohdr->numseq)
		params.sequence = 0;

	float dt = params.m_clTime - params.m_clOldTime;

	if (dt < 0.0)
		dt = 0;

	else if (dt > 1.0)
		dt = 1;

	pseqdesc = (mstudioseqdesc_t*)((byte*)g_pstudiohdr + g_pstudiohdr->seqindex) + params.sequence;


	HL_StudioPlayerBlend(pseqdesc, &iBlend, &params.final_angles[0]);

	params.prevangles[0] = params.final_angles[0];
	params.blending[0] = iBlend;
	params.prevblending[0] = params.blending[0];
	HL_StudioEstimateGait(params);

	// calc side to side turning
	flYaw = params.final_angles[1] - params.gaityaw;
	flYaw = flYaw - (int)(flYaw / 360) * 360;
	if (flYaw < -180.0f) flYaw = flYaw + 360.0f;
	if (flYaw > 180.0f) flYaw = flYaw - 360.0f;

	if (flYaw > 120.0f)
	{
		params.gaityaw = params.gaityaw - 180.0f;
		params.m_flGaitMovement = -params.m_flGaitMovement;
		flYaw = flYaw - 180.0f;
	}
	else if (flYaw < -120.0f)
	{
		params.gaityaw = params.gaityaw + 180.0f;
		params.m_flGaitMovement = -params.m_flGaitMovement;
		flYaw = flYaw + 180.0f;
	}

	// adjust torso
	params.controller[0] = ((flYaw / 4.0f) + 30.0f) / (60.0f / 255.0f);
	params.controller[1] = ((flYaw / 4.0f) + 30.0f) / (60.0f / 255.0f);
	params.controller[2] = ((flYaw / 4.0f) + 30.0f) / (60.0f / 255.0f);
	params.controller[3] = ((flYaw / 4.0f) + 30.0f) / (60.0f / 255.0f);
	params.prevcontroller[0] = params.controller[0];
	params.prevcontroller[1] = params.controller[1];
	params.prevcontroller[2] = params.controller[2];
	params.prevcontroller[3] = params.controller[3];

	params.final_angles[1] = params.gaityaw;
	if (params.final_angles[1] < -0) params.final_angles[1] += 360.0f;
	params.prevangles[1] = params.final_angles[1];

	if (params.gaitsequence >= g_pstudiohdr->numseq)
		params.gaitsequence = 0;

	pseqdesc = (mstudioseqdesc_t*)((byte*)g_pstudiohdr + g_pstudiohdr->seqindex) + params.gaitsequence;

	// calc gait frame
	if (pseqdesc->linearmovement[0] > 0)
		params.gaitframe += (params.m_flGaitMovement / pseqdesc->linearmovement[0]) * pseqdesc->numframes;
	else params.gaitframe += pseqdesc->fps * dt;

	// do modulo
	params.gaitframe = params.gaitframe - (int)(params.gaitframe / pseqdesc->numframes) * pseqdesc->numframes;
	if (params.gaitframe < 0) params.gaitframe += pseqdesc->numframes;
}


void StudioProcessGait(player_anim_params_s& params)
{
	mstudioseqdesc_t* pseqdesc;
	float dt = params.m_clTime - params.m_clOldTime;

	if (dt < 0.0)
		dt = 0;

	else if (dt > 1.0)
		dt = 1;

	CalculateYawBlend(params);
	CalculatePitchBlend(params);
	auto ent = INDEXENT(params.playerId);
	if (!ent)
	{
		return;
	}
	studiohdr_t* pstudiohdr = (studiohdr_t*)GET_MODEL_PTR(ent);

	if (!pstudiohdr)
		return;

	pseqdesc = (mstudioseqdesc_t*)((byte*)pstudiohdr + pstudiohdr->seqindex) + params.gaitsequence;

	// calc gait frame
	if (pseqdesc->linearmovement.x > 0.0f)
		params.gaitframe += (params.m_flGaitMovement / pseqdesc->linearmovement.x) * pseqdesc->numframes;
	else
		params.gaitframe += params.framerate * pseqdesc->fps * dt;

	// do modulo
	params.gaitframe -= int(params.gaitframe / pseqdesc->numframes) * pseqdesc->numframes;

	if (params.gaitframe < 0)
		params.gaitframe += pseqdesc->numframes;
}

qboolean CL_FindInterpolationUpdates(int host, int target, int sequence, float targettime, player_anim_params_s** ph0, player_anim_params_s** ph1)
{
	qboolean	extrapolate = true;
	int	i, i0, i1, imod;
	float	at;

	i0 = (sequence) & SV_UPDATE_MASK;
	i1 = (sequence - 1) & SV_UPDATE_MASK;
	imod = i0;

	for (i = 1; i < SV_UPDATE_BACKUP - 1; i++)
	{
		// key on packet time (m_clTime), not animtime: animtime only changes on sequence change
		at = player_params_history[host].hist[(imod - i) & SV_UPDATE_MASK][target].m_clTime;

		if (at == 0.0)
			break;

		if (at < targettime)
		{
			i0 = ((imod - i) + 1) & SV_UPDATE_MASK;
			i1 = (imod - i) & SV_UPDATE_MASK;
			extrapolate = false;
			break;
		}
	}

	if (ph0 != NULL) *ph0 = &player_params_history[host].hist[i0][target];
	if (ph1 != NULL) *ph1 = &player_params_history[host].hist[i1][target];
	
	return extrapolate;
}

void NormalizeAngles(vec3_t& angles)
{
	int i;
	// Normalize angles
	for (i = 0; i < 3; i++)
	{
		if (angles[i] > 180.0)
		{
			angles[i] -= 360.0;
		}
		else if (angles[i] < -180.0)
		{
			angles[i] += 360.0;
		}
	}
}

inline void InterpolateAngles(vec3_t start, vec3_t end, vec3_t& output, float frac)
{
	int i;
	float ang1, ang2;
	float d;

	NormalizeAngles(start);
	NormalizeAngles(end);

	for (i = 0; i < 3; i++)
	{
		ang1 = start[i];
		ang2 = end[i];

		d = ang2 - ang1;
		if (d > 180)
		{
			d -= 360;
		}
		else if (d < -180)
		{
			d += 360;
		}

		output[i] = ang1 + d * frac;
	}

	NormalizeAngles(output);
}
float CL_PureOrigin(int host, int target, float t, vec3_t& outorigin, vec3_t& outangles)
{
	player_anim_params_s* ph0, * ph1;
	float				t1, t0;
	float				frac = 0.f;
	vec3_t				delta;
	vec3_t				pos, angles;
	if (host)
	{
		auto _host_client = api->GetClient(host-1);
		// newest sample = the slot being written now (outgoing_sequence); +1 would be a stale slot from 64 packets ago
		CL_FindInterpolationUpdates(host, target, _host_client->netchan.outgoing_sequence, t, &ph0, &ph1);
	}
	else
	{
		CL_FindInterpolationUpdates(host, target, ServerFrameId, t, &ph0, &ph1);
	}

	if (!ph0 || !ph1)
		return 0.0f;

	t0 = ph0->m_clTime;
	t1 = ph1->m_clTime;


	if (t0 != 0)
	{
		VectorSubtract(ph0->origin, ph1->origin, delta);

#define bound( min, num, max )	((num) >= (min) ? ((num) < (max) ? (num) : (max)) : (min))
		if (t0 != t1)
			frac = bound(0, (t - t1) / (t0 - t1), 1.2);
		else
			frac = 1.0f;
		//frac = (t - t1) / (t0 - t1);
		VectorMA(ph1->origin, frac, delta, pos);
		InterpolateAngles(ph0->angles, ph1->angles, angles, frac);

		VectorCopy(pos, outorigin);
		VectorCopy(angles, outangles);
	}
	else
	{
		VectorCopy(ph1->origin, outorigin);
		VectorCopy(ph1->angles, outangles);
	}
	return frac;
}


float BitAngle(float fAngle, int numbits)
{
	if (numbits >= 32) {
		return fAngle;
	}

	unsigned int shift = (1 << numbits);
	unsigned int mask = shift - 1;

	int d = (int)(shift * fmod((double)fAngle, 360.0)) / 360;
	d &= mask;

	float angle =  (float)(d * (360.0 / (1 << numbits)));


	if (angle > 180.0)
	{
		angle -= 360.0;
	}
	else if (angle < -180.0)
	{
		angle += 360.0;
	}

	return angle;
}

float BitTime8(float f2)
{
	int32 twVal = (int)(f2 * 100.0);
	return (float)(twVal / 100.0);
}

void ProcessAnimParams(int id, int host_id, player_anim_params_s& params, player_anim_params_s& prev_params, entity_state_s* state)
{
	int i;
	float frac = 0.f;
	if (state)
	{
		params = prev_params;
		params.playerId = state->number;
		params.sequence = state->sequence;
		params.gaitsequence = state->gaitsequence;
		params.frame = uint32_t(state->frame);
		params.angles.x = BitAngle(state->angles.x, 16);
		params.angles.y = BitAngle(state->angles.y, 16);
		params.angles.z = BitAngle(state->angles.z, 16);

		params.origin.x = int(state->origin.x * 32) / 32.f;
		params.origin.y = int(state->origin.y * 32) / 32.f;
		params.origin.z = int(state->origin.z * 32) / 32.f;


		params.animtime = BitTime8(state->animtime);
		params.framerate = state->framerate;
		params.controller[0] = state->controller[0];
		params.controller[1] = state->controller[1];
		params.controller[2] = state->controller[2];
		params.controller[3] = state->controller[3];
		params.blending[0] = state->blending[0];
		params.blending[1] = state->blending[1];
		params.m_clTime = gpGlobals->time;

		params.m_clOldTime = prev_params.m_clTime;

		float t = gpGlobals->time;
		if (host_id)
		{	
			auto _host_client = api->GetClient(host_id - 1);
			// lerp_msec is client-controlled: clamp like the engine's unlag (0..0.1s) so a client can't pick its own rewind time
			g_gaitStep = clamp<float>(_host_client->lastcmd.msec * 0.001f, 0.002f, 0.02f); // msec = client frame time, client-controlled -> clamped
			float lerp = _host_client->lastcmd.lerp_msec * 0.001f;
			if (lerp > 0.1f)
				HBF_LOG(2, id, "host %d lerp %.3f clamped to 0.1", host_id, lerp);
			t -= clamp<float>(lerp, 0.0f, 0.1f);
		}
		else
		{
			g_gaitStep = 0; // host 0 has no viewer frame time
			params.final_angles = state->angles;
			params.final_origin = state->origin;
		}
		frac = CL_PureOrigin(host_id, id, t, params.final_origin, params.final_angles);
		if (prev_params.m_clTime)
		{
			params.m_prevgaitorigin = prev_params.final_origin;
		}
		else
		{
			HBF_LOG(1, id, "first update (host %d): gait state seeded", host_id);
			// no previous slot (spawn / first update): dt=0, no fake velocity, gait starts facing the view
			params.m_clOldTime = params.m_clTime;
			params.m_prevgaitorigin = params.final_origin;
			params.gaityaw = params.final_angles.y;
		}

		params.prevangles = prev_params.final_angles;

		if (params.sequence < 0)
			params.sequence = 0;

		// sequence has changed: latch the old pose (sequence/frame/blends) for the 0.2s transition.
		// prevsequence/prevframe/prevseqblending/sequencetime are inherited from prev_params
		// and must only be overwritten here, otherwise the latch lives for one frame only.
		if (params.sequence != prev_params.sequence)
		{
			HBF_LOG(1, id, "seq %d -> %d (prevframe %.2f, host %d)", prev_params.sequence, params.sequence, prev_params.f, host_id);
			params.sequencetime = params.animtime + 0.01f;
			params.prevsequence = prev_params.sequence;
			params.prevframe = prev_params.f;
			for (int i = 0; i < 2; i++)
				params.prevseqblending[i] = prev_params.blending[i];
		}


		// copy controllers
		for (i = 0; i < 4; i++)
		{
			if (params.controller[i] != prev_params.controller[i])
				params.prevcontroller[i] = prev_params.controller[i];
		}

		// copy blends
		for (i = 0; i < 2; i++)
			params.prevblending[i] = prev_params.blending[i];


	}

	if (g_eGameType == GT_CStrike || g_eGameType == GT_CZero)
	{
		if (params.gaitsequence)
		{
			StudioProcessGait(params);
			CS_StudioProcessParams(id, params);
		}
		else
		{
			params.controller[0] = 127;
			params.controller[1] = 127;
			params.controller[2] = 127;
			params.controller[3] = 127;
			params.prevcontroller[0] = params.controller[0];
			params.prevcontroller[1] = params.controller[1];
			params.prevcontroller[2] = params.controller[2];
			params.prevcontroller[3] = params.controller[3];

			CalculatePitchBlend(params);
			CalculateYawBlend(params);
		}
	}
	else
	{
		if (params.gaitsequence)
		{
			HL_StudioProcessGait(params);
			//params.angles[0] = -params.angles[0]; // stupid quake bug
			//params.angles[0] = 0.0f;
		}
		else
		{
			params.controller[0] = 127;
			params.controller[1] = 127;
			params.controller[2] = 127;
			params.controller[3] = 127;
			params.prevcontroller[0] = params.controller[0];
			params.prevcontroller[1] = params.controller[1];
			params.prevcontroller[2] = params.controller[2];
			params.prevcontroller[3] = params.controller[3];
		}
	}

	if (state && phbf_developer && phbf_developer->value >= 2 && id >= 0 && id < MAX_CLIENTS)
	{
		static double nextdump[2][MAX_CLIENTS]; // [0] server frame (host 0), [1] per-viewer packets, so host>0 lines are not starved
		double& nd = nextdump[host_id != 0][id];
		if (gpGlobals->time >= nd)
		{
			nd = gpGlobals->time + 0.5;
			HBF_LOG(2, id, "host %d seq %d gait %d gaityaw %.1f yaw %.1f state %.1f blend %d/%d frac %.2f dt %.3f moved %.2f lerp %dms vel %.0f | z %.1f %s gaitframe %.1f mod %.2f twist %.1f",
				host_id, params.sequence, params.gaitsequence, params.gaityaw, params.final_angles.y, state->angles.y, // state = raw yaw of this packet; yaw != state while standing = stale history
				params.blending[0], params.blending[1], frac, params.m_clTime - params.m_clOldTime,
				(params.final_origin - state->origin).Length(),
				host_id ? (int)api->GetClient(host_id - 1)->lastcmd.lerp_msec : 0, state->velocity.Length(), // moved/vel*1000 = effective delay in ms
				params.final_origin.z, (INDEXENT(id + 1)->v.flags & FL_DUCKING) ? "duck" : "stand", params.gaitframe,
				params.m_flYawModifier, remainderf(state->angles.y - params.gaityaw, 360.0f)); // mod 0.05 = legs planted, 3.5 = legs following; twist = torso vs legs
		}
	}
}

// The same ray against OUR pose of the target (bones of the acked frame, boxes padded like the engine's 0.5 clienttrace size, then 1, 2, 4, 8).
// Engine says MISS but ours says HIT = the engine tested a different pose than ours. Both say miss = the pose itself is off, "hits at +N" says by how much.
static const char* HBF_OwnRay(edict_t* te, const float* v1, const float* d, float len)
{
	static char out[64];
	CS_StudioSetupBones(api->GetModel(te->v.modelindex), 0, 0, te->v.angles, te->v.origin, te->v.controller, te->v.blending, -1, te);
	if (!g_pstudiohdr)
		return "no model";
	auto hb = (const mstudiobbox_t*)((const byte*)g_pstudiohdr + g_pstudiohdr->hitboxindex);
	for (float pad : { 0.5f, 1.f, 2.f, 4.f, 8.f })
		for (int i = 0; i < g_pstudiohdr->numhitboxes; i++)
		{
			if (hb[i].bone < 0 || hb[i].bone >= g_pstudiohdr->numbones)
				continue;
			const float(*m)[4] = (*g_pBoneTransform)[hb[i].bone];
			float o[3] = {}, l[3] = {}, t0 = 0.f, t1 = len; // ray in the bone's frame (rigid bones: transpose = inverse)
			for (int k = 0; k < 3; k++)
				for (int a = 0; a < 3; a++)
				{
					o[k] += m[a][k] * (v1[a] - m[a][3]);
					l[k] += m[a][k] * d[a];
				}
			bool ok = true;
			for (int k = 0; k < 3 && ok; k++)
			{
				float lo = hb[i].bbmin[k] - pad, hi = hb[i].bbmax[k] + pad;
				if (fabsf(l[k]) < 1e-6f)
					ok = o[k] >= lo && o[k] <= hi;
				else
				{
					float a = (lo - o[k]) / l[k], b = (hi - o[k]) / l[k];
					t0 = fmaxf(t0, fminf(a, b));
					t1 = fminf(t1, fmaxf(a, b));
					ok = t0 <= t1;
				}
			}
			if (ok)
			{
				if (pad == 0.5f)
					snprintf(out, sizeof out, "HIT box %d group %d", i, hb[i].group);
				else
					snprintf(out, sizeof out, "miss, hits with boxes +%.0f (box %d group %d)", pad, i, hb[i].group);
				return out;
			}
		}
	return "miss, nothing within +8";
}

// hbf_developer 1+: log every bullet of a human shooter against the pose the engine rewound the targets to (this is what the shot really tests):
// HIT = player + hitgroup; MISS = the nearest player the ray passed within 80 units of, and by how much it missed his origin (horizontal / vertical).
// Stand hull origin is mid-body: +-36 up/down standing, +-18 ducking, so "up 30" is a head-height miss.
// ponytail: a "bullet" = any trace longer than 1000 units while the shooter holds attack; the status-bar trace of a firing player is logged too (harmless extra line).
void HBF_TraceLinePost(const float* v1, const float* v2, int, edict_t* skip, TraceResult* tr)
{
	// IN_ATTACK: the "Enemy:" status bar fires a 2048-unit trace every ~0.2s from every player; without this it floods the log
	if (!g_hbfShooter || skip != g_hbfShooter || !(skip->v.button & IN_ATTACK) || (skip->v.flags & FL_FAKECLIENT) || !HBF_Dev(1, ENTINDEX(skip) - 1))
		RETURN_META(MRES_IGNORED);
	const int sid = ENTINDEX(skip) - 1, maxc = api->GetMaxClients();
	float d[3] = { v2[0] - v1[0], v2[1] - v1[1], v2[2] - v1[2] };
	const float len = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
	if (len < 1000.f)
		RETURN_META(MRES_IGNORED);
	for (float& c : d) c /= len;

	int hit = tr->pHit ? ENTINDEX(tr->pHit) : 0, target = (hit >= 1 && hit <= maxc) ? hit : 0;
	float best = 80.f, off[3] = {}, along = 0.f;
	for (int t = 1; t <= maxc; t++)
	{
		auto tc = api->GetClient(t - 1);
		if (t - 1 == sid || !tc || !tc->active || tc->edict->v.deadflag || (target && t != target))
			continue;
		const float* o = tc->edict->v.origin;
		float rel[3] = { o[0] - v1[0], o[1] - v1[1], o[2] - v1[2] };
		float a = rel[0] * d[0] + rel[1] * d[1] + rel[2] * d[2];
		if (a <= 0.f || a > len + 64.f) // +64: a hit ends inside the target, its origin can lie just past the trace end
			continue;
		float p[3] = { v1[0] + d[0] * a - o[0], v1[1] + d[1] * a - o[1], v1[2] + d[2] * a - o[2] };
		float dist = sqrtf(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]);
		if (target || dist < best)
		{
			best = dist; along = a; target = t;
			off[0] = p[0]; off[1] = p[1]; off[2] = p[2];
		}
	}
	if (!target)
	{
		HBF_LOG(1, sid, "shot MISS (no player within 80 units of the ray)");
		RETURN_META(MRES_IGNORED);
	}
	auto te = api->GetClient(target - 1)->edict;
	auto th = (studiohdr_t*)GET_MODEL_PTR(te);
	HBF_LOG(1, sid, "shot %s p%d dist %.0f ray-vs-origin: side %.1f up %.1f | target speed %.0f %s | hitboxes %d cache %.0f",
		hit == target ? "HIT" : "MISS near", target, along, sqrtf(off[0] * off[0] + off[1] * off[1]), off[2],
		te->v.velocity.Length(), (te->v.flags & FL_DUCKING) ? "ducking" : "standing", th ? th->numhitboxes : -1, r_cachestudio ? r_cachestudio->value : -1.f);
	{
		// snapshot staleness: age = shot time - time of the acked packet the pose came from, lag = packets in flight, cmd = this move's msec
		auto sc = api->GetClient(sid);
		HBF_LOG(1, sid, "  ack age %.0fms lag %d pkts cmd %dms rest %.0fms | target seq %d frame %.2f gait %d gaitframe %.2f", (gpGlobals->time - player_params[target - 1].m_clTime) * 1000.f,
			sc->netchan.outgoing_sequence - sc->netchan.incoming_acknowledged, (int)sc->lastcmd.msec, (g_svNow - sc->svtimebase) * 1000.0,
			player_params[target - 1].sequence, player_params[target - 1].f, player_params[target - 1].gaitsequence, player_params[target - 1].gaitframe); // rest = msec of moves still to run in this packet: must be 0..~100
		char* ui = g_engfuncs.pfnGetInfoKeyBuffer(sc->edict);
		HBF_LOG(1, sid, "  shooter updaterate %s interp %s rate %s lw %s lc %s unlag_pose %.0f", g_engfuncs.pfnInfoKeyValue(ui, "cl_updaterate"),
			g_engfuncs.pfnInfoKeyValue(ui, "ex_interp"), g_engfuncs.pfnInfoKeyValue(ui, "rate"), g_engfuncs.pfnInfoKeyValue(ui, "cl_lw"),
			g_engfuncs.pfnInfoKeyValue(ui, "cl_lc"), phbf_unlag_pose ? phbf_unlag_pose->value : -1.f);
	}
	if (hit == target)
		HBF_LOG(1, sid, "  hitgroup %d", tr->iHitgroup);
	if (te->v.modelindex && !nofind)
		HBF_LOG(1, sid, "  ours: %s", HBF_OwnRay(te, v1, d, len));
	RETURN_META(MRES_IGNORED);
}

void PlayerPostThinkPost(edict_t* pEntity)
{
	nofind = 0;
	g_hbfShooter = nullptr;
	HBF_ShieldSkip(false);

	auto maxclients = api->GetMaxClients();
	for (int id = 1; id <= maxclients; id++)
	{
		auto cl = api->GetClient(id - 1);
		if (!cl || !cl->active)
			continue;

		size_t frame_index = SV_UPDATE_MASK & (ServerFrameId);

		player_params[id - 1] = player_params_history[0].hist[frame_index][id - 1];
	}
	RETURN_META(MRES_IGNORED);
}


int	(AddToFullPackPost)(struct entity_state_s* state, int e, edict_t* ent, edict_t* host, int hostflags, int player, unsigned char* pSet)
{
	int i;
	auto host_id = ENTINDEX(host);
	auto _host_client = api->GetClient(host_id-1);
	// orig ret 0 = entity culled (PVS/invisible): `state` is then leftover memory, never this player's pose. Feeding it to the gait/history poisons legs yaw.
	if (!player || ent == host || !META_RESULT_ORIG_RET(int))
	{
		RETURN_META_VALUE(MRES_IGNORED, 0);
	}
	auto id = ENTINDEX(ent) - 1;
	// Slots are only written while the target is visible, so slot N-1 may be left over from an older peek (logs: dt 0.9..6 s). The client keeps the
	// last state it saw: use that when it is newer than slot N-1. time check = a second build in the same frame must not use itself as "previous".
	auto& cur = player_params_history[host_id].hist[SV_UPDATE_MASK & (_host_client->netchan.outgoing_sequence)][id];
	auto& slot = player_params_history[host_id].hist[SV_UPDATE_MASK & (_host_client->netchan.outgoing_sequence - 1)][id];
	auto& seen = g_lastSeen[host_id][id];
	ProcessAnimParams(id, host_id, cur, (slot.m_clTime < seen.m_clTime && seen.m_clTime < gpGlobals->time) ? seen : slot, state);
	seen = cur;

	RETURN_META_VALUE(MRES_IGNORED, 0);
}

static bool Init = false;


int (*Server_GetBlendingInterfaceOrig)(int version, struct sv_blending_interface_s** ppinterface, struct engine_studio_api_s* pstudio, float* rotationmatrix, float* bonetransform);
int Server_GetBlendingInterface(int version, struct sv_blending_interface_s** ppinterface, struct engine_studio_api_s* pstudio, float* rotationmatrix, float* bonetransform)
{
	orig_ppinterface = ppinterface;
	if(Server_GetBlendingInterfaceHook)
		subhook_remove(Server_GetBlendingInterfaceHook);
	if(Server_GetBlendingInterfaceOrig)
		Server_GetBlendingInterfaceOrig(version, ppinterface, pstudio, rotationmatrix, bonetransform);
	orig_interface = **ppinterface;
	if(Server_GetBlendingInterfaceHook)
		subhook_install(Server_GetBlendingInterfaceHook);
	if (version != SV_BLENDING_INTERFACE_VERSION)
		return 0;

	if (g_eGameType == GT_CStrike || g_eGameType == GT_CZero)
		(*ppinterface)->SV_StudioSetupBones = decltype((*ppinterface)->SV_StudioSetupBones)(CS_StudioSetupBones);
	else
		(*ppinterface)->SV_StudioSetupBones = decltype((*ppinterface)->SV_StudioSetupBones)(HL_StudioSetupBones);


	IEngineStudio.Mem_Calloc = pstudio->Mem_Calloc;
	IEngineStudio.Cache_Check = pstudio->Cache_Check;
	IEngineStudio.LoadCacheFile = pstudio->LoadCacheFile;
	IEngineStudio.Mod_Extradata = ((struct server_studio_api_s*)pstudio)->Mod_Extradata;

	g_pRotationMatrix = (float(*)[3][4])rotationmatrix;
	g_pBoneTransform = (float(*)[128][3][4])bonetransform;

	return 1;
}

void NormalizePath(char* path)
{
	for (char* cp = path; *cp; cp++) {
		if (isupper(*cp))
			*cp = tolower(*cp);

		if (*cp == '\\')
			*cp = '/';
	}
}

void HF_Exec_Config()
{
	if (!g_ExecConfigCmd[0]) {
		return;
	}

	g_engfuncs.pfnServerCommand(g_ExecConfigCmd);
	g_engfuncs.pfnServerExecute();
}

bool HF_Init_Config()
{
	const char* pszGameDir = GET_GAME_INFO(PLID, GINFO_GAMEDIR);
	const char* pszPluginDir = GET_PLUGIN_PATH(PLID);

	char szRelativePath[MAX_PATH];
	strncpy(szRelativePath, &pszPluginDir[strlen(pszGameDir) + 1], sizeof(szRelativePath) - 1);
	szRelativePath[sizeof(szRelativePath) - 1] = '\0';
	NormalizePath(szRelativePath);

	char* pos = strrchr(szRelativePath, '/');
	if (pos) {
		*(pos + 1) = '\0';
	}

	snprintf(g_ExecConfigCmd, sizeof(g_ExecConfigCmd), "exec \"%s%s\"\n", szRelativePath, CFG_FILE);
	return true;
}

#if defined(__linux__) || defined(__APPLE__)
void* dlsym_hook(void* __restrict __handle,
	const char* __restrict __name)
{
	subhook_remove(dlsymHook);
	auto ret = dlsym(__handle, __name);
	if (__name && !strcmp(__name, "Server_GetBlendingInterface"))
	{
		ret = (void*)Server_GetBlendingInterface;
	}
	else
	{
		subhook_install(dlsymHook);
	}

	return ret;
}

#else

FARPROC WINAPI GetProcAddressHooked(
	_In_ HMODULE hModule,
	_In_ LPCSTR lpProcName)
{
	subhook_remove(GetProcAddressHook);
	auto ret = GetProcAddress(hModule, lpProcName);
	if (lpProcName && !strcmp(lpProcName, "Server_GetBlendingInterface"))
	{
		ret = (FARPROC)Server_GetBlendingInterface;
	}
	else
	{
		subhook_install(GetProcAddressHook);
	}

	return ret;
}
#endif
bool OnMetaAttach()
{

	if (Init)
	{
		return Init;
	}
	api = std::make_unique<rehlds_api>();
	if (!api->Init())
	{		
		if (g_RehldsApi)
		{
			UTIL_ServerPrint("Hitbox fixer is not compatible with your ReHLDS version. Hitbox Fixer needs at least 3.10 version.");
			return false;
		}
		api = std::make_unique<hlds_api>();
		if (!api->Init())
		{
			UTIL_ServerPrint("Hitbox fixer is not compatible with your HLDS version. Create issue on github [https://github.com/Garey27/hitbox_fixer].");
			return false;
		}
	}

	sv_unlag = g_engfuncs.pfnCVarGetPointer("sv_unlag");
	sv_maxunlag = g_engfuncs.pfnCVarGetPointer("sv_maxunlag");
	sv_unlagpush = g_engfuncs.pfnCVarGetPointer("sv_unlagpush");
	r_cachestudio = g_engfuncs.pfnCVarGetPointer("r_cachestudio");

	CVAR_REGISTER(&hf_hitbox_fix);
	phf_hitbox_fix = CVAR_GET_POINTER(hf_hitbox_fix.name);
	CVAR_REGISTER(&hbf_developer);
	phbf_developer = CVAR_GET_POINTER(hbf_developer.name);
	CVAR_REGISTER(&hbf_developer_player);
	CVAR_REGISTER(&hbf_gait_track);
	phbf_gait_track = CVAR_GET_POINTER(hbf_gait_track.name);
	CVAR_REGISTER(&hbf_zoff_stand);
	phbf_zoff_stand = CVAR_GET_POINTER(hbf_zoff_stand.name);
	CVAR_REGISTER(&hbf_off_head);
	phbf_off_head = CVAR_GET_POINTER(hbf_off_head.name);
	CVAR_REGISTER(&hbf_off_leg);
	phbf_off_leg = CVAR_GET_POINTER(hbf_off_leg.name);
	CVAR_REGISTER(&hbf_zoff_duck);
	phbf_zoff_duck = CVAR_GET_POINTER(hbf_zoff_duck.name);
	CVAR_REGISTER(&hbf_gait_fast);
	phbf_gait_fast = CVAR_GET_POINTER(hbf_gait_fast.name);
	CVAR_REGISTER(&hbf_gait_move);
	phbf_gait_move = CVAR_GET_POINTER(hbf_gait_move.name);
	CVAR_REGISTER(&hbf_gait_duck);
	phbf_gait_duck = CVAR_GET_POINTER(hbf_gait_duck.name);
	CVAR_REGISTER(&hbf_gait_slow);
	phbf_gait_slow = CVAR_GET_POINTER(hbf_gait_slow.name);
	CVAR_REGISTER(&hbf_gait_thresh);
	phbf_gait_thresh = CVAR_GET_POINTER(hbf_gait_thresh.name);
	CVAR_REGISTER(&hbf_unlag_pose);
	phbf_unlag_pose = CVAR_GET_POINTER(hbf_unlag_pose.name);
	phbf_developer_player = CVAR_GET_POINTER(hbf_developer_player.name);

	HF_Init_Config();
	HF_Exec_Config();

	char gameDir[512];
	GET_GAME_DIR(gameDir);
	char* a = gameDir;
	int i = 0;

	while (gameDir[i])
		if (gameDir[i++] == '/')
			a = &gameDir[i];

	std::string linux_game_library = "cs.so";
	std::string game_library = "mp.dll";

	if (g_eGameType == GT_Unitialized)
	{
		if (!strcmp(a, "valve"))
		{
			game_library = "hl.dll";
			linux_game_library = "hl.so";
			g_eGameType = GT_HL1;
		}
		else if (!strcmp(a, "ag"))
		{
			game_library = "ag.dll";
			linux_game_library = "ag.so";
			g_eGameType = GT_HL1;
		}
		else if (!strcmp(a, "firearms"))
		{
			game_library = "firearms.dll";
			linux_game_library = "fa_i386.so";
			g_eGameType = GT_HL1;
		}
		else if (!strcmp(a, "cstrike") || !strcmp(a, "cstrike_beta"))
		{
			g_eGameType = GT_CStrike;
		}
		else if (!strcmp(a, "czero"))
		{
			g_eGameType = GT_CZero;
		}
		else if (!strcmp(a, "czeror"))
		{
			g_eGameType = GT_CZeroRitual;
		}
		else if (!strcmp(a, "terror"))
		{
			g_eGameType = GT_TerrorStrike;
		}
		else if (!strcmp(a, "tfc"))
		{
			g_eGameType = GT_TFC;
		}
	}
	if (g_eGameType != GT_CZero && g_eGameType != GT_CStrike && g_eGameType != GT_HL1)
	{
		UTIL_ServerPrint("Hitbox fixer is not ready for your mod. (%s). Create issue on github [https://github.com/Garey27/hitbox_fixer] if you wanna see support for this game.", game_library.c_str());
		return false;
	}

#if defined(__linux__) || defined(__APPLE__)


	ModuleInfo info = Handles::GetModuleInfo(linux_game_library.c_str());
	Server_GetBlendingInterfaceOrig = decltype(Server_GetBlendingInterfaceOrig)(dlsym(info.handle, "Server_GetBlendingInterface"));
	if (Server_GetBlendingInterfaceOrig)
	{
		Server_GetBlendingInterfaceHook = subhook_new(
			(void*)Server_GetBlendingInterfaceOrig, (void*)Server_GetBlendingInterface, (subhook_flags_t)0);
		subhook_install(Server_GetBlendingInterfaceHook);
	}
	else
	{
		dlsymHook = subhook_new(
			(void*)dlsym, (void*)dlsym_hook, (subhook_flags_t)0);
		subhook_install(dlsymHook);
	}

#else
	Server_GetBlendingInterfaceOrig = decltype(Server_GetBlendingInterfaceOrig)(GetProcAddress((HMODULE)GetModuleHandleA(game_library.c_str()), "Server_GetBlendingInterface"));
	if (Server_GetBlendingInterfaceOrig)
	{
		Server_GetBlendingInterfaceHook = subhook_new(
			(void*)Server_GetBlendingInterfaceOrig, (void*)Server_GetBlendingInterface, (subhook_flags_t)0);
		subhook_install(Server_GetBlendingInterfaceHook);
	}
	else
	{

		GetProcAddressHook = subhook_new(
			(void*)GetProcAddress, (void*)GetProcAddressHooked, (subhook_flags_t)0);
		subhook_install(GetProcAddressHook);
	}
#endif
	Init = true;
	return true;
}


void OnMetaDetach()
{
	subhook_remove(Server_GetBlendingInterfaceHook);
	(*orig_ppinterface)->SV_StudioSetupBones = orig_interface.SV_StudioSetupBones;
	
}
