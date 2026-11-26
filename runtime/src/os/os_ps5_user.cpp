// SPDX-License-Identifier: GPL-3.0-or-later
// os_ps5_user.cpp: the console user a PS5 title runs for (nxos_console_user), through libSceUserService. The services keep each user's
// saves apart by it (services/common.cpp save_dir) and name the account after them.
#include <cstdint>
#include <string>

#if defined(NXRT_PS5)

#include "nx_os.h"
#include "nxrt/log.h"

extern "C" {
// libSceUserService (link stubs in the payload SDK, no header; the public PS4 SDK's signatures, which the console keeps)
int sceUserServiceInitialize(const void* params);
int sceUserServiceGetInitialUser(int32_t* user_id);
int sceUserServiceGetLoginUserIdList(int32_t* list);
int sceUserServiceGetUserName(int32_t user_id, char* name, size_t size);
}

namespace {

constexpr const char* kTag = "os";
constexpr int kAlreadyInitialized = static_cast<int>(0x80960003u);   // SCE_USER_SERVICE_ERROR_ALREADY_INITIALIZED
// The pseudo ids that name no person: SCE_USER_SERVICE_USER_ID_INVALID (-1), _EVERYONE (0xFE), _SYSTEM (0xFF).
constexpr int32_t kEveryone = 0xFE, kSystem = 0xFF;
// SceUserServiceLoginUserIdList holds SCE_USER_SERVICE_MAX_LOGIN_USERS ids (4 on the PS4); the call writes that many. The rest of a
// larger buffer stays -1, so the PS5 may log in more users without overrunning it.
constexpr int kLoginSlots = 64;

}  // namespace

// The user the system started the title for (the one who picked it on the home screen) and their name. Only a person counts: no started
// user, or a pseudo id, is refused. The login list only confirms the user: one it does not hold is logged and taken all the same, as a
// refusal would put the user's saves out of reach (save_dir) on a list call that answers otherwise than the PS4 SDK's. The platform layer
// initialises the user service too (for the pad, gfx/platform_ps5.cpp, which only logs the result): whichever call comes second answers
// "already initialised", and any other answer is logged, the started user telling whether the service works.
bool nxos_console_user(uint32_t* id, std::string* name) {
    const int init = sceUserServiceInitialize(nullptr);
    if (init != 0 && init != kAlreadyInitialized) NXLOG_W(kTag, "user service: sceUserServiceInitialize answered 0x%08x", static_cast<unsigned>(init));
    int32_t user = -1;
    if (const int rc = sceUserServiceGetInitialUser(&user); rc != 0 || user < 0 || user == kEveryone || user == kSystem) {
        NXLOG_E(kTag, "user service: no started user (sceUserServiceGetInitialUser 0x%08x, user %d)", static_cast<unsigned>(rc), user);
        return false;
    }
    int32_t login[kLoginSlots];
    for (int32_t& l : login) l = -1;
    if (const int rc = sceUserServiceGetLoginUserIdList(login); rc == 0) {
        bool in = false;
        for (const int32_t l : login) in = in || l == user;
        if (!in) NXLOG_W(kTag, "user service: the started user %d is not in the login list: taken all the same", user);
    } else {
        NXLOG_W(kTag, "user service: sceUserServiceGetLoginUserIdList answered 0x%08x: user %d taken as logged in", static_cast<unsigned>(rc), user);
    }
    char buf[65] = {};   // a PS5 user name is at most 16 characters; room for them in UTF-8
    if (sceUserServiceGetUserName(user, buf, sizeof buf - 1) != 0) buf[0] = 0;
    *id = static_cast<uint32_t>(user);
    *name = buf;
    return true;
}

#endif  // NXRT_PS5
