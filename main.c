#include <pspkernel.h>
#include <pspdebug.h>
#include <pspdisplay.h>
#include <pspctrl.h>
#include <pspgu.h>
#include <pspgum.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

PSP_MODULE_INFO("UltimateSimPSP", 0, 1, 0);
PSP_MAIN_THREAD_ATTR(THREAD_ATTR_USER | THREAD_ATTR_VFPU);

#define BUF_WIDTH (512)
#define SCR_WIDTH (480)
#define SCR_HEIGHT (272)
#define DEG2RAD (3.14159265f / 180.0f)

#define MAX_CARS 20
#define MAX_WAYPOINTS 400
#define MAX_TRIANGLES 4500
#define MAX_REPLAY_FRAMES 3600 // 60 detik replay @ 60fps (hemat RAM PSP)
#define MAX_REPLAY_CAMS 16

static unsigned int __attribute__((aligned(16))) list[262144];

enum GameState { STATE_MENU, STATE_RACING, STATE_REPLAY, STATE_RESULTS };
int current_state = STATE_MENU;

// --- STRUKTUR DATA KONFIGURASI ---
typedef struct {
    float race_duration_minutes, real_time_scale, grid_spacing_m;
    int total_grid_cars, rolling_start;
    float sc_crash_threshold_g, sc_speed_limit_kmh;
    int sc_laps_duration;
    float aero_flip_speed_kmh, aero_lift_sensitivity;
} RaceRulesConfig;

typedef struct {
    float ai_skill_min, ai_skill_max, ai_aggression;
    float ai_corner_braking_margin, ai_overtake_distance_m;
    float ai_pit_fuel_threshold_liters, ai_pit_tire_wear_threshold;
} AIConfig;

typedef struct {
    int dynamic_weather_enabled;
    float initial_rain_intensity, weather_change_probability;
    float weather_transition_speed, track_drying_rate, puddle_aquaplaning_risk;
} WeatherConfig;

typedef struct {
    float dist, height, pitch, fov;
} CamModePreset;

typedef struct {
    int type; // 0 = diam, 1 = bergerak
    float x, y, z, move_vx, move_vz, duration;
} ReplayCamNode;

// --- WAYPOINT RACING LINE AI ---
typedef struct {
    float x, y, z;
    float target_speed; // m/s
} Waypoint;

// --- STRUKTUR MOBIL (PEMAIN & 19 AI + SAFETY CAR) ---
typedef struct {
    int active;
    int is_player;
    int is_safety_car;
    float x, y, z;
    float vx, vy, vz;          // Termasuk kecepatan vertikal vy untuk mobil terbang/terbalik
    float speed, lateral_speed;
    float heading, angular_vel;
    float pitch, roll;         // Sudut bodi (bisa berputar 180 derajat jika terbalik!)
    float pitch_vel, roll_vel; // Kecepatan putar saat crash aerodinamika
    int is_airborne, is_flipped;

    // Transmisi & Mesin
    int gear;                  // -1: R, 0: N, 1..6: Gigi Maju
    float rpm;
    float steer_current, wheel_spin;

    // Simulasi & Strategi
    float tire_wear, tire_temp, fuel, battery, body_health, engine_health;
    float ai_skill;
    int current_wp;
    int lap;
    int finished;
    float total_distance;
} CarEntity;

// --- FRAME REPLAY ---
typedef struct {
    float x[MAX_CARS], y[MAX_CARS], z[MAX_CARS];
    float heading[MAX_CARS], pitch[MAX_CARS], roll[MAX_CARS];
} ReplayFrame;

typedef struct {
    unsigned int color;
    float x, y, z;
} Vertex;

typedef struct {
    float x1, y1, z1, x2, y2, z2, x3, y3, z3;
    float min_x, max_x, min_z, max_z;
} GroundTriangle;

typedef struct {
    float x1, y1, z1, x2, y2, z2, nx, nz;
} WallSegment;

// --- VARIABEL GLOBAL ---
CarEntity cars[MAX_CARS];
CarEntity safety_car;
Waypoint racing_line[MAX_WAYPOINTS];
int waypoint_count = 0;

ReplayFrame replay_buffer[MAX_REPLAY_FRAMES];
int replay_frame_count = 0;
int replay_play_idx = 0;
float replay_cam_timer = 0.0f;
int current_replay_cam = 0;

ReplayCamNode replay_cams[MAX_REPLAY_CAMS];
int replay_cam_count = 0;

RaceRulesConfig rules_cfg;
AIConfig ai_cfg;
WeatherConfig weather_cfg;
CamModePreset cam_modes[5];

Vertex player_car_verts[4000]; int player_car_vcount = 0;
Vertex ai_car_verts[4000];     int ai_car_vcount = 0;
Vertex sc_car_verts[4000];     int sc_car_vcount = 0;
Vertex wheel_verts[1500];      int wheel_vcount = 0;
Vertex circuit_verts[MAX_TRIANGLES * 3]; int circuit_vcount = 0;

GroundTriangle ground_tris[MAX_TRIANGLES]; int ground_tri_count = 0;
WallSegment wall_segs[MAX_TRIANGLES];      int wall_seg_count = 0;

// Status Balapan Global
double race_time_remaining_sec = 7200.0; // Default 2 jam
int white_flag_lap = 0; // 1 jika waktu habis dan leader sedang menyelesaikan lap terakhir
int checkered_flag = 0;
int sc_active = 0;
int sc_laps_left = 0;
float current_rain = 0.0f;
float target_rain = 0.0f;
float track_wetness = 0.0f;
float world_time_hours = 14.0f;

// Kamera & Kontrol
int active_cam_mode = 0; // 0: Chase, 1: Cockpit, 2: Bumper, 3: Hood, 4: Onboard
float look_yaw_offset = 0.0f; // Rotasi 90 derajat kiri/kanan & 180 derajat look back
int is_recording_line = 0;

// --- FUNGSI LOADER .OBJ & COLLISION ---
int load_obj_mesh(const char* filename, Vertex* out_verts, int max_verts, unsigned int color, int is_circuit) {
    FILE* file = fopen(filename, "r");
    if (!file) return 0;
    float* tv = (float*)malloc(sizeof(float) * 3 * 8000);
    if (!tv) { fclose(file); return 0; }
    int v_idx = 0, out_idx = 0;
    char line[256];
    while (fgets(line, sizeof(line), file)) {
        if (strncmp(line, "v ", 2) == 0 && v_idx < 8000) {
            if (sscanf(line + 2, "%f %f %f", &tv[v_idx*3], &tv[v_idx*3+1], &tv[v_idx*3+2]) == 3) v_idx++;
        } else if (strncmp(line, "f ", 2) == 0 && out_idx + 3 <= max_verts) {
            int f[4] = {0,0,0,0}, cnt = 0;
            char* tok = strtok(line + 2, " \(\r\\)n");
            while (tok && cnt < 4) { f[cnt++] = atoi(tok) - 1; tok = strtok(NULL, " \(\r\\)n"); }
            if (cnt >= 3) {
                int tris[2][3] = {{f[0], f[1], f[2]}, {f[0], f[2], f[3]}};
                int num_t = (cnt == 4 && out_idx + 6 <= max_verts) ? 2 : 1;
                for (int t = 0; t < num_t; t++) {
                    unsigned int c = color;
                    if (is_circuit && tris[t][0] >= 0 && tris[t][1] >= 0) {
                        float dy = fabs(tv[tris[t][1]*3+1] - tv[tris[t][0]*3+1]);
                        if (dy > 0.35f) c = 0xFF2222CC; // Dinding merah
                    }
                    for (int i = 0; i < 3; i++) {
                        int idx = tris[t][i];
                        if (idx >= 0 && idx < v_idx) {
                            out_verts[out_idx].x = tv[idx*3];
                            out_verts[out_idx].y = tv[idx*3+1];
                            out_verts[out_idx].z = tv[idx*3+2];
                            out_verts[out_idx].color = (i == 0) ? c : (c & 0xFFCCCCCC);
                            out_idx++;
                        }
                    }
                }
            }
        }
    }
    free(tv); fclose(file);
    return out_idx;
}

void build_circuit_data() {
    ground_tri_count = 0; wall_seg_count = 0;
    for (int i = 0; i + 2 < circuit_vcount; i += 3) {
        float x1 = circuit_verts[i].x, y1 = circuit_verts[i].y, z1 = circuit_verts[i].z;
        float x2 = circuit_verts[i+1].x, y2 = circuit_verts[i+1].y, z2 = circuit_verts[i+1].z;
        float x3 = circuit_verts[i+2].x, y3 = circuit_verts[i+2].y, z3 = circuit_verts[i+2].z;
        float ux = x2-x1, uy = y2-y1, uz = z2-z1;
        float vx = x3-x1, vy = y3-y1, vz = z3-z1;
        float nx = uy*vz - uz*vy, ny = uz*vx - ux*vz, nz = ux*vy - uy*vx;
        float len = sqrtf(nx*nx + ny*ny + nz*nz);
        if (len < 0.0001f) continue;
        ny /= len;
        if (fabs(ny) > 0.5f && ground_tri_count < MAX_TRIANGLES) {
            GroundTriangle* gt = &ground_tris[ground_tri_count++];
            gt->x1 = x1; gt->y1 = y1; gt->z1 = z1;
            gt->x2 = x2; gt->y2 = y2; gt->z2 = z2;
            gt->x3 = x3; gt->y3 = y3; gt->z3 = z3;
            gt->min_x = fminf(x1, fminf(x2, x3)); gt->max_x = fmaxf(x1, fmaxf(x2, x3));
            gt->min_z = fminf(z1, fminf(z2, z3)); gt->max_z = fmaxf(z1, fmaxf(z2, z3));
        } else if (fabs(ny) <= 0.5f && wall_seg_count < MAX_TRIANGLES) {
            WallSegment* ws = &wall_segs[wall_seg_count++];
            ws->x1 = x1; ws->y1 = y1; ws->z1 = z1;
            ws->x2 = x2; ws->y2 = y2; ws->z2 = z2;
            float wl = sqrtf(nx*nx + nz*nz);
            ws->nx = (wl > 0.001f) ? nx/wl : 0.0f;
            ws->nz = (wl > 0.001f) ? nz/wl : 0.0f;
        }
    }
}

float get_ground_y(float px, float pz, float cur_y, int* found) {
    *found = 0; float best_y = cur_y, min_d = 9999.0f;
    for (int i = 0; i < ground_tri_count; i++) {
        GroundTriangle* gt = &ground_tris[i];
        if (px < gt->min_x || px > gt->max_x || pz < gt->min_z || pz > gt->max_z) continue;
        float det = (gt->z2 - gt->z3)*(gt->x1 - gt->x3) + (gt->x3 - gt->x2)*(gt->z1 - gt->z3);
        if (fabs(det) < 0.0001f) continue;
        float l1 = ((gt->z2 - gt->z3)*(px - gt->x3) + (gt->x3 - gt->x2)*(pz - gt->z3)) / det;
        float l2 = ((gt->z3 - gt->z1)*(px - gt->x3) + (gt->x1 - gt->x3)*(pz - gt->z3)) / det;
        float l3 = 1.0f - l1 - l2;
        if (l1 >= -0.01f && l2 >= -0.01f && l3 >= -0.01f) {
            float y = l1*gt->y1 + l2*gt->y2 + l3*gt->y3;
            if (fabs(y - cur_y) < 4.0f && fabs(y - cur_y) < min_d) {
                min_d = fabs(y - cur_y); best_y = y; *found = 1;
            }
        }
    }
    return best_y;
}

// --- PARSER SEMUA FILE KONFIGURASI (.TXT) ---
void load_configs() {
    // 1. Race Rules
    rules_cfg.race_duration_minutes = 120.0f; rules_cfg.real_time_scale = 1.0f;
    rules_cfg.total_grid_cars = 20; rules_cfg.grid_spacing_m = 8.0f;
    rules_cfg.sc_crash_threshold_g = 6.5f; rules_cfg.sc_laps_duration = 2;
    rules_cfg.sc_speed_limit_kmh = 90.0f; rules_cfg.aero_flip_speed_kmh = 210.0f;
    rules_cfg.aero_lift_sensitivity = 1.0f;
    FILE* fr = fopen("race_rules.txt", "r");
    if (fr) {
        char line[128], key[64]; float val;
        while (fgets(line, sizeof(line), fr)) {
            if (sscanf(line, "%63[^=]=%f", key, &val) == 2) {
                if (strcmp(key, "race_duration_minutes") == 0) rules_cfg.race_duration_minutes = val;
                else if (strcmp(key, "real_time_scale") == 0) rules_cfg.real_time_scale = val;
                else if (strcmp(key, "total_grid_cars") == 0) rules_cfg.total_grid_cars = (int)fminf(MAX_CARS, fmaxf(1, val));
                else if (strcmp(key, "grid_spacing_m") == 0) rules_cfg.grid_spacing_m = val;
                else if (strcmp(key, "sc_crash_threshold_g") == 0) rules_cfg.sc_crash_threshold_g = val;
                else if (strcmp(key, "sc_laps_duration") == 0) rules_cfg.sc_laps_duration = (int)val;
                else if (strcmp(key, "sc_speed_limit_kmh") == 0) rules_cfg.sc_speed_limit_kmh = val;
                else if (strcmp(key, "aero_flip_speed_kmh") == 0) rules_cfg.aero_flip_speed_kmh = val;
                else if (strcmp(key, "aero_lift_sensitivity") == 0) rules_cfg.aero_lift_sensitivity = val;
            }
        }
        fclose(fr);
    }

    // 2. AI Behavior
    ai_cfg.ai_skill_min = 0.92f; ai_cfg.ai_skill_max = 1.03f; ai_cfg.ai_aggression = 0.65f;
    ai_cfg.ai_corner_braking_margin = 1.05f; ai_cfg.ai_overtake_distance_m = 15.0f;
    ai_cfg.ai_pit_fuel_threshold_liters = 6.0f; ai_cfg.ai_pit_tire_wear_threshold = 0.35f;
    FILE* fa = fopen("ai_behavior.txt", "r");
    if (fa) {
        char line[128], key[64]; float val;
        while (fgets(line, sizeof(line), fa)) {
            if (sscanf(line, "%63[^=]=%f", key, &val) == 2) {
                if (strcmp(key, "ai_skill_min") == 0) ai_cfg.ai_skill_min = val;
                else if (strcmp(key, "ai_skill_max") == 0) ai_cfg.ai_skill_max = val;
                else if (strcmp(key, "ai_aggression") == 0) ai_cfg.ai_aggression = val;
                else if (strcmp(key, "ai_corner_braking_margin") == 0) ai_cfg.ai_corner_braking_margin = val;
                else if (strcmp(key, "ai_overtake_distance_m") == 0) ai_cfg.ai_overtake_distance_m = val;
                else if (strcmp(key, "ai_pit_fuel_threshold_liters") == 0) ai_cfg.ai_pit_fuel_threshold_liters = val;
                else if (strcmp(key, "ai_pit_tire_wear_threshold") == 0) ai_cfg.ai_pit_tire_wear_threshold = val;
            }
        }
        fclose(fa);
    }

    // 3. Weather Dynamic
    weather_cfg.dynamic_weather_enabled = 1; weather_cfg.initial_rain_intensity = 0.0f;
    weather_cfg.weather_change_probability = 0.35f; weather_cfg.weather_transition_speed = 0.002f;
    weather_cfg.track_drying_rate = 0.0015f; weather_cfg.puddle_aquaplaning_risk = 0.85f;
    FILE* fw = fopen("weather_dynamic.txt", "r");
    if (fw) {
        char line[128], key[64]; float val;
        while (fgets(line, sizeof(line), fw)) {
            if (sscanf(line, "%63[^=]=%f", key, &val) == 2) {
                if (strcmp(key, "dynamic_weather_enabled") == 0) weather_cfg.dynamic_weather_enabled = (int)val;
                else if (strcmp(key, "initial_rain_intensity") == 0) weather_cfg.initial_rain_intensity = val;
                else if (strcmp(key, "weather_change_probability") == 0) weather_cfg.weather_change_probability = val;
                else if (strcmp(key, "weather_transition_speed") == 0) weather_cfg.weather_transition_speed = val;
                else if (strcmp(key, "track_drying_rate") == 0) weather_cfg.track_drying_rate = val;
                else if (strcmp(key, "puddle_aquaplaning_risk") == 0) weather_cfg.puddle_aquaplaning_risk = val;
            }
        }
        fclose(fw);
    }

    // 4. Kamera 5 Mode POV
    cam_modes[0] = (CamModePreset){ 5.5f, 1.9f, -10.0f, 75.0f}; // Chase
    cam_modes[1] = (CamModePreset){-0.15f, 0.92f, -2.0f, 68.0f}; // Cockpit
    cam_modes[2] = (CamModePreset){-2.10f, 0.45f,  0.0f, 80.0f}; // Bumper
    cam_modes[3] = (CamModePreset){-0.80f, 1.05f, -4.0f, 75.0f}; // Hood
    cam_modes[4] = (CamModePreset){ 0.35f, 1.35f, -8.0f, 72.0f}; // Onboard T-Cam
    FILE* fk = fopen("kamera.txt", "r");
    if (fk) {
        char line[128], key[64]; float val;
        while (fgets(line, sizeof(line), fk)) {
            int m;
            if (sscanf(line, "cam_%d_dist=%f", &m, &val) == 2 && m >= 0 && m < 5) cam_modes[m].dist = val;
            else if (sscanf(line, "cam_%d_height=%f", &m, &val) == 2 && m >= 0 && m < 5) cam_modes[m].height = val;
            else if (sscanf(line, "cam_%d_pitch=%f", &m, &val) == 2 && m >= 0 && m < 5) cam_modes[m].pitch = val;
            else if (sscanf(line, "cam_%d_fov=%f", &m, &val) == 2 && m >= 0 && m < 5) cam_modes[m].fov = val;
        }
        fclose(fk);
    }

    // 5. Replay Cameras
    replay_cam_count = 0;
    FILE* frc = fopen("replay_cameras.txt", "r");
    if (frc) {
        char line[128]; float val; int idx;
        while (fgets(line, sizeof(line), frc)) {
            if (sscanf(line, "cam_count=%f", &val) == 1) replay_cam_count = (int)fminf(MAX_REPLAY_CAMS, val);
            else if (sscanf(line, "rcam_%d_type=%f", &idx, &val) == 2 && idx >= 1 && idx <= MAX_REPLAY_CAMS) replay_cams[idx-1].type = (int)val;
            else if (sscanf(line, "rcam_%d_x=%f", &idx, &val) == 2 && idx >= 1 && idx <= MAX_REPLAY_CAMS) replay_cams[idx-1].x = val;
            else if (sscanf(line, "rcam_%d_y=%f", &idx, &val) == 2 && idx >= 1 && idx <= MAX_REPLAY_CAMS) replay_cams[idx-1].y = val;
            else if (sscanf(line, "rcam_%d_z=%f", &idx, &val) == 2 && idx >= 1 && idx <= MAX_REPLAY_CAMS) replay_cams[idx-1].z = val;
            else if (sscanf(line, "rcam_%d_move_vx=%f", &idx, &val) == 2 && idx >= 1 && idx <= MAX_REPLAY_CAMS) replay_cams[idx-1].move_vx = val;
            else if (sscanf(line, "rcam_%d_move_vz=%f", &idx, &val) == 2 && idx >= 1 && idx <= MAX_REPLAY_CAMS) replay_cams[idx-1].move_vz = val;
            else if (sscanf(line, "rcam_%d_duration=%f", &idx, &val) == 2 && idx >= 1 && idx <= MAX_REPLAY_CAMS) replay_cams[idx-1].duration = val;
        }
        fclose(frc);
    }

    // 6. Racing Line AI
    waypoint_count = 0;
    FILE* frl = fopen("racing_line.txt", "r");
    if (frl) {
        char line[128]; float wx, wy, wz, wspd;
        while (fgets(line, sizeof(line), frl) && waypoint_count < MAX_WAYPOINTS) {
            if (sscanf(line, "%f %f %f %f", &wx, &wy, &wz, &wspd) == 4) {
                racing_line[waypoint_count++] = (Waypoint){wx, wy, wz, wspd};
            }
        }
        fclose(frl);
    }
    // Buat oval default jika belum ada racing_line.txt
    if (waypoint_count == 0) {
        for (int i = 0; i < 60; i++) {
            float a = (i / 60.0f) * 2.0f * 3.14159265f;
            racing_line[waypoint_count++] = (Waypoint){ sinf(a)*120.0f, 0.0f, cosf(a)*200.0f, 45.0f };
        }
    }
}

void save_racing_line() {
    FILE* f = fopen("racing_line.txt", "w");
    if (!f) return;
    for (int i = 0; i < waypoint_count; i++) {
        fprintf(f, "%.2f %.2f %.2f %.2f\n", racing_line[i].x, racing_line[i].y, racing_line[i].z, racing_line[i].target_speed);
    }
    fclose(f);
}

// --- INISIALISASI START BALAPAN (20 MOBIL DI GRID) ---
void start_session(int is_time_trial) {
    load_configs();
    player_car_vcount = load_obj_mesh("mobil.obj", player_car_verts, 4000, 0xFF1111EE, 0);
    ai_car_vcount     = load_obj_mesh("mobil2.obj", ai_car_verts, 4000, 0xFFDD4411, 0);
    if (ai_car_vcount == 0) { memcpy(ai_car_verts, player_car_verts, sizeof(player_car_verts)); ai_car_vcount = player_car_vcount; }
    sc_car_vcount     = load_obj_mesh("safetycar.obj", sc_car_verts, 4000, 0xFF00DDDD, 0);
    if (sc_car_vcount == 0) { memcpy(sc_car_verts, player_car_verts, sizeof(player_car_verts)); sc_car_vcount = player_car_vcount; }
    wheel_vcount      = load_obj_mesh("roda.obj", wheel_verts, 1500, 0xFF222222, 0);
    circuit_vcount    = load_obj_mesh("circuit.obj", circuit_verts, MAX_TRIANGLES * 3, 0xFF777777, 1);
    build_circuit_data();

    race_time_remaining_sec = rules_cfg.race_duration_minutes * 60.0;
    white_flag_lap = 0;
    checkered_flag = 0;
    sc_active = 0;
    current_rain = weather_cfg.initial_rain_intensity;
    target_rain = current_rain;
    replay_frame_count = 0;

    int total_cars = is_time_trial ? 1 : rules_cfg.total_grid_cars;
    memset(cars, 0, sizeof(cars));

    for (int i = 0; i < total_cars; i++) {
        cars[i].active = 1;
        cars[i].is_player = (i == 0) ? 1 : 0;
        // Susun formasi grid 2x2 berjarak mundur dari garis start
        float side = (i % 2 == 0) ? -2.2f : 2.2f;
        float row_back = -(i / 2) * rules_cfg.grid_spacing_m;
        cars[i].x = side;
        cars[i].z = row_back;
        int f = 0;
        cars[i].y = get_ground_y(cars[i].x, cars[i].z, 0.0f, &f) + 0.05f;
        cars[i].gear = 1;
        cars[i].tire_wear = 1.0f;
        cars[i].tire_temp = 45.0f;
        cars[i].fuel = 65.0f;
        cars[i].battery = 4.0f;
        cars[i].body_health = 1.0f;
        cars[i].engine_health = 1.0f;
        cars[i].ai_skill = ai_cfg.ai_skill_min + ((float)(i % 5) / 5.0f) * (ai_cfg.ai_skill_max - ai_cfg.ai_skill_min);
        cars[i].lap = 1;
    }

    memset(&safety_car, 0, sizeof(CarEntity));
    safety_car.is_safety_car = 1;
    current_state = STATE_RACING;
}

// --- SISTEM CUACA DINAMIS REAL-TIME ---
void update_dynamic_weather(float dt) {
    if (!weather_cfg.dynamic_weather_enabled) return;

    // Peluang perubahan cuaca alami setiap beberapa detik
    if ((rand() % 10000) < (int)(weather_cfg.weather_change_probability * 10.0f)) {
        target_rain = (float)(rand() % 100) / 100.0f;
        if (target_rain < 0.35f) target_rain = 0.0f; // Lebih sering cerah/berawan
    }

    if (current_rain < target_rain) current_rain = fminf(target_rain, current_rain + weather_cfg.weather_transition_speed * dt);
    else if (current_rain > target_rain) current_rain = fmaxf(target_rain, current_rain - weather_cfg.weather_transition_speed * dt);

    // Kebasahan aspal (track wetness) naik saat hujan, mengering perlahan saat berhenti hujan
    if (current_rain > 0.05f) {
        track_wetness = fminf(1.0f, track_wetness + current_rain * 0.01f * dt);
    } else {
        track_wetness = fmaxf(0.0f, track_wetness - weather_cfg.track_drying_rate * dt);
    }
}

// --- FISIKA MOBIL + AERODINAMIKA CRASH (TERBANG/TERBALIK) + AI + SAFETY CAR ---
void update_single_car(CarEntity* c, int idx, SceCtrlData pad, SceCtrlData old_pad
