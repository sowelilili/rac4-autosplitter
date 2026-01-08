//
// Created by Vetle Hjelle on 9/14/2021.
//

#include "include/customtypes.h"
#include "include/ratchetron.h"
#include "include/syscall8.h"
#include "printf.h"


#include <cell/pad.h>
#include <sys/sys_types.h>
#include <sys/socket.h>
#include <netex/errno.h>

typedef unsigned char BYTE;

// Commands
#define CMD_RESET   0x01
#define CMD_SPLIT   0x02
#define CMD_PAUSE   0x03
#define CMD_UNPAUSE 0x04

#define ADDR_QUITTING_HOOK  0x00013780
#define ADDR_LOADING_HOOK_1 0x00011884
#define ADDR_LOADING_HOOK_2 0x00011904
#define ADDR_QUITTING_VAL   0x01700000
#define ADDR_LOADING_VAL    0x01710000
#define ADDR_SOFTLOCKS      0x011C04C0
#define ADDR_VOX_HP         0x449BEAD0
#define ADDR_CUTSCENE_PTR   0x00B36DE8
// #define ADDR_REQUEST_PLANET 0x009C3240;
// #define ADDR_REQUEST_LOAD   0x00B0FD84;
#define ADDR_CURRENT_PLANET 0x009C3240
#define ADDR_DEST_PLANET    0x00B36DD0
#define ADDR_REQUEST_LOAD   0x00B36DCC
#define ADDR_TUTORIAL_FLAG  0x00B1F46C
#define ADDR_INGAME_NOTMENU 0x00B1F460

#define PLANET_MAINMENU      0
#define PLANET_DREADZONE     1
#define PLANET_GHOST_STATION 14
#define PLANET_INTERIOR      15

#define STATUS_INGAME         0
#define STATUS_QUIT_PENDING   1
#define STATUS_QUIT           2
#define STATUS_INGAME_PENDING 3

#define PID_BAD UINT32_MAX

static ssize_t send_cmd(int32_t s, char cmd, char packet, int32_t flag) {
    char buf[1];
    ssize_t res;

    buf[0] = cmd;
    res = send(s, &buf, 1, flag);
    if (res < 0) return res;

    buf[0] = packet;
    res = send(s, &buf, 1, flag);
    return res;
}

unsigned int try_get_pid() {
    u32 pid_list[16];
    { system_call_3(SC_COBRA_SYSCALL8, SYSCALL8_OPCODE_PS3MAPI, PS3MAPI_OPCODE_GET_ALL_PROC_PID, (u64)pid_list); }
    if (pid_list[2] != 0) {
        return pid_list[2];
    }
    return PID_BAD;
}

typedef struct GameState {
    int   planet;
    int   destPlanet;
    int   requestLoad;
    int   inGame;
    float voxHP;
    int   cutscenePtr;
    int   tutorialFlag;
    char  quitRequested;
} GameState;

static void ps3mapi_get_memory_multi(u32 pid, u32 address, char *mem, u32 size) {
    for (u32 i = 0; i < size; i++) {
        ps3mapi_get_memory(pid, address + i, mem + i, 1);
    }
}

GameState get_current_gamestate(unsigned int pid) {
    GameState curr;
    if (IS_INGAME && pid != PID_BAD) {
        ps3mapi_get_memory_multi(pid, ADDR_CURRENT_PLANET, (char*)&curr.planet, 4);
        ps3mapi_get_memory_multi(pid, ADDR_DEST_PLANET, (char*)&curr.destPlanet, 4);
        ps3mapi_get_memory_multi(pid, ADDR_REQUEST_LOAD, (char*)&curr.requestLoad, 4);
        ps3mapi_get_memory_multi(pid, ADDR_INGAME_NOTMENU, (char*)&curr.inGame, 4);
        ps3mapi_get_memory_multi(pid, ADDR_VOX_HP, (char*)&curr.voxHP, 4);
        ps3mapi_get_memory_multi(pid, ADDR_CUTSCENE_PTR, (char*)&curr.cutscenePtr, 4);
        ps3mapi_get_memory_multi(pid, ADDR_TUTORIAL_FLAG, (char*)&curr.tutorialFlag, 4);
        ps3mapi_get_memory(pid, ADDR_QUITTING_VAL, (char*)&curr.quitRequested, 1);
    } 
    return curr;
}

char reset_needed(GameState prev, GameState curr) {
    char started_loading = !prev.requestLoad && curr.requestLoad;
    return started_loading && !curr.tutorialFlag && curr.destPlanet == 1;
}

int highest_planet = 0;

char planet_order_from_index(int planet) {
    char planet_order[12] = {
        1, 2, 4, 5, 6, 8, 7, 10, 11, 13, 14, 15
    };

    for (int i = 0; i < 12; i++) {
        if (planet_order[i] == planet) return i + 1;
    } 
    return 0;
}

char split_needed(GameState prev, GameState curr) {
    // Lifted from the autosplitter logic, idk how much of this is needed
    char started_loading = !prev.requestLoad && curr.requestLoad;
    char planet_change_split = 
        started_loading && curr.inGame && curr.destPlanet != 15;
    
    char on_interior = curr.planet == PLANET_INTERIOR;
    char cutscene_changed = !prev.cutscenePtr && curr.cutscenePtr;
    char vox_split = on_interior && curr.voxHP < 0.0f && cutscene_changed;

    return planet_change_split || vox_split;
}

void patch_game_code(unsigned int pid, unsigned int base_addr, unsigned int* instrs, char len) {
    for (int i = 0; i < len; i ++) {
        unsigned int offset = i * 4;
        unsigned int instr = instrs[i];
        ps3mapi_patch_process(pid, base_addr + offset, (const char*)&instr, 4);
    }
}

void apply_game_patches(unsigned int pid) {
    // Patch game to tell us when it's requested a quit
    // This replaces some logging inside the game's quit-requested callback
    unsigned int quit_hook[3] = {
        0x386000ff,
        0x3C800170,
        0x98640000
    };
    patch_game_code(pid, ADDR_QUITTING_HOOK, quit_hook, 3);

    // Patch the game to tell us when it's loaded the SCE logo
    unsigned int launch_hook[10] = {
        0x9421fff0,
        0x90610008,    
        0x9081000c,    
        0x386000ff,        
        0x3c800171,      
        0x98640000,    
        0x80610008,     
        0x8081000c,    
        0x38210010,    
        0x4bffff60     
    };
    patch_game_code(pid, ADDR_LOADING_HOOK_2, launch_hook, 10);
    // Branch to the above code
    unsigned int instr = 0x48000080;
    ps3mapi_patch_process(pid, ADDR_LOADING_HOOK_1, (const char*)&instr, 4);
}


int handle_connection() {
    printf2("rac4-autosplitter starting!\n");
    int list_s = slisten(APIPORT, 128);
    if (list_s < 0) {
        printf2("list_s error: %d\n", list_s);
        return list_s;
    }
    active_socket[2] = list_s;

    int conn_s = accept(list_s, NULL, NULL);
    if (conn_s < 0) {
        printf2("conn error: %d\n", conn_s);
        return conn_s;
    }

    sys_net_sockinfo_t conn_info;
    sys_net_get_sockinfo(conn_s, &conn_info, 1);

    int sock_flag = 1;
    int res = setsockopt(conn_s, IPPROTO_TCP, TCP_NODELAY, (char *) &sock_flag, sizeof(int));
    if (res < 0) {
        printf2("setsockopt error: %d\n", res);
        return res;
    }

    unsigned int pid = PID_BAD;
    // Wait until we're in game to start
    while (1) {
        if (IS_INGAME) {
            pid = try_get_pid();
            if (pid != PID_BAD) break;
        }    
        sys_ppu_thread_yield();
        sys_timer_sleep(1);
    }

    printf2("found PID: %d\n", pid);
    vshNotify_WithIcon(ICON_NETWORK, "Autosplitter connected!");
    int status = STATUS_INGAME;

    apply_game_patches(pid);

    int error = 0;
    char sce_value = 0;
    GameState prev = get_current_gamestate(pid);
    GameState curr;

    while (error >= 0) {
        switch (status) {
            case STATUS_INGAME:
                // Immediately bail if we see a quit requested anywhere
                if (prev.quitRequested || (curr = get_current_gamestate(pid), curr.quitRequested)) {
                    memset(&prev, 0, sizeof(GameState));
                    memset(&curr, 0, sizeof(GameState));

                    status = STATUS_QUIT_PENDING;
                    pid = PID_BAD;
                    continue;
                }

                if (reset_needed(prev, curr)) {
                    error = send_cmd(conn_s, CMD_RESET, 0, 0);

                } else if (split_needed(prev, curr)) {
                    error = send_cmd(conn_s, CMD_SPLIT, (char)curr.destPlanet, 0);
                }

                prev = curr;
                break;

            case STATUS_QUIT_PENDING:
                // Wait for IS_INGAME to change before pausing autosplitter
                if (!IS_INGAME) {
                    status = STATUS_QUIT;
                    error = send_cmd(conn_s, CMD_PAUSE, 0, 0);
                }

                break;

            case STATUS_QUIT:
                // When we get back in game, try to re-establish state
                if (IS_INGAME) {
                    // ToD autosplitter does this, might help with crashing
                    sys_ppu_thread_yield();
                    sys_timer_sleep(1);

                    pid = try_get_pid();
                    // Wait before retrying
                    if (pid == PID_BAD) continue;
                    printf2("got reconnect PID: %d\n", pid);

                    apply_game_patches(pid);
                    status = STATUS_INGAME_PENDING;
                }
                
                break;

            case STATUS_INGAME_PENDING:
                // Wait for SCE logo before going back to truly ingame
                sce_value = 0;
                // Sanity check, this should always be true
                if (IS_INGAME && pid != PID_BAD) {
                    ps3mapi_get_memory(pid, ADDR_LOADING_VAL, &sce_value, 1);
                }
                
                if (sce_value == (char)0xFF) {
                    status = STATUS_INGAME;
                    error = send_cmd(conn_s, CMD_UNPAUSE, 0, 0);
                }

                break;
        }

        sys_ppu_thread_yield();
        sys_timer_usleep(8333);
    }

    socketclose(conn_s);
    return error;
}

void ps3mapi_thread(__attribute__((unused)) u64 arg)
{
    // ignore SIGPIPE?
    // signal(13, (void (*)(int))1);

    int core_minversion = 0;
    {
        system_call_2(SC_COBRA_SYSCALL8, SYSCALL8_OPCODE_PS3MAPI, PS3MAPI_OPCODE_GET_CORE_MINVERSION);
        core_minversion = (int)(p1);
    }

    // Check if ps3mapi core has a compatible min_version
    if(!((core_minversion != 0) && (PS3MAPI_CORE_MINVERSION == core_minversion))) {
        vshNotify_WithIcon(ICON_ERROR, (char *)"Internal PS3MAPI version not supported!");
        sys_ppu_thread_exit(1);
    }
    
    // Retry if simply closed by other side
    int error = 0;
    while (error == 0 || /* when RaCMAN closed */ error == -2147417568) {
        if (error != 0) vshNotify_WithIcon(ICON_NETWORK, "Autosplitter disconnected.");
        // Network loop/autosplitter logic lies here
        error = handle_connection();
        printf2("dropped connection with error %d\n", error);
    }

    char buf[32];
    sprintf(buf, "Autosplitter exiting: %d\n", error);
    vshNotify_WithIcon(ICON_NETWORK, buf);
    printf2("ps3mapi_thead exiting: %d\n", error);

    sys_ppu_thread_exit(0);
}
