/* System services for an offline, single-user console:
 *   - one local user (id 1) who is logged in but not signed in to PSN;
 *   - network cable unplugged: NetCtl disconnected, sockets unavailable;
 *   - common dialogs complete immediately (no UI is drawn yet);
 *   - the whole package is installed (PlayGo reports every chunk local).
 * Every entry here is an explicit contract; unknown functions still stop. */
#define _GNU_SOURCE
#include "runtime.h"
#include "input_policy.h"
#include "runtime_dlc_diag.h"
#include "gpu/exmbogpu.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#endif

#define USER_ID 1
#define MAX_USER_ID 4 /* local co-op players 2..4 are logged in per runtime_pad_users() */
#define ORBIS_OK 0
#define USER_INVALID_ARGUMENT ((int32_t)0x80960005)
#define USER_NO_EVENT ((int32_t)0x80960007)
#define SYSTEM_NO_EVENT ((int32_t)0x80A10004)
#define SYSTEM_PARAMETER ((int32_t)0x80A10003)
#define NET_CTL_NOT_CONNECTED ((int32_t)0x80412108)
#define NET_CTL_INVALID_ADDR ((int32_t)0x80412107)
#define NP_SIGNED_OUT ((int32_t)0x80550006)
#define NP_INVALID_ARGUMENT ((int32_t)0x80550003)
#define NET_ENETUNREACH ((int32_t)0x80410133)
#define NET_EINVAL ((int32_t)0x80410116)
#define HTTP_NETWORK ((int32_t)0x80431063)
#define DIALOG_NOT_INITIALIZED ((int32_t)0x80B80003)
#define PLAYGO_BAD_HANDLE ((int32_t)0x80B20009)
#define PLAYGO_BAD_POINTER ((int32_t)0x80B2000A)
#define PLAYGO_BAD_SIZE ((int32_t)0x80B2000B)
#define PLAYGO_BAD_CHUNK ((int32_t)0x80B2000C)
#define AUDIO_IN_NOT_OPENED ((int32_t)0x80260109)
#define TROPHY_INVALID ((int32_t)0x80551604)
#define TROPHY_INVALID_ID ((int32_t)0x8055160A)
#define TROPHY_ALREADY_UNLOCKED ((int32_t)0x8055160C)

static pthread_mutex_t lock=PTHREAD_MUTEX_INITIALIZER;
static int next_id=1;
static int new_id(void) { pthread_mutex_lock(&lock); int id=next_id++; pthread_mutex_unlock(&lock); return id; }
static void note(const char *what) { printf("Runtime: %s\n",what); }

/* ---- UserService ---- */
static int login_event_pending=1;
static unsigned users_reported; /* bit N: the game knows user N (2..4) is logged in */
static ABI int32_t user_initialize(const void *params) { (void)params; note("UserService initialized (user 1 logged in)"); return 0; }
static ABI int32_t user_terminate(void) { return 0; }
static ABI int32_t user_initial(int32_t *id) { if (!id) return USER_INVALID_ARGUMENT; *id=USER_ID; return 0; }
static ABI int32_t user_list(int32_t *ids) {
    if (!ids) return USER_INVALID_ARGUMENT;
    const unsigned mask=runtime_pad_users();
    pthread_mutex_lock(&lock);
    users_reported=mask; /* the game knows it now */
    pthread_mutex_unlock(&lock);
    ids[0]=USER_ID;
    for (int u=2;u<=MAX_USER_ID;++u) ids[u-1]=mask & (1u<<u) ? u : -1;
    return 0;
}
/* The next user (2..4) that logged in or out since the game last heard: its id, *login 1 for a
 * login; 0 when none changed. */
static int user_changed(int *login) {
    const unsigned mask=runtime_pad_users();
    pthread_mutex_lock(&lock);
    const unsigned diff=mask^users_reported;
    int user=0;
    for (int u=2;u<=MAX_USER_ID && !user;++u) if (diff & (1u<<u)) user=u;
    if (user) users_reported^=1u<<user;
    pthread_mutex_unlock(&lock);
    if (!user) return 0;
    *login=(mask>>user)&1;
    printf("Runtime: user %d logged %s\n",user,*login ? "in" : "out");
    return user;
}
/* The game learns about logins from a callback (sceUserServiceRegisterEventCallback). The pad
 * module calls runtime_user_events from player 1's pad read; logins are checked about twice a
 * second, and the callback runs there, on that game thread. A joining player's profile list
 * (runtime_profiles.c) is driven from there on every read. */
typedef ABI void (*UserEventCallback)(const int32_t *event,void *arg);
static UserEventCallback user_callback;
static void *user_callback_arg;
static ABI int32_t user_register_callback(UserEventCallback callback,void *arg) {
    pthread_mutex_lock(&lock); user_callback=callback; user_callback_arg=arg; pthread_mutex_unlock(&lock);
    return 0;
}
static ABI int32_t user_unregister_callback(void) {
    pthread_mutex_lock(&lock); user_callback=NULL; pthread_mutex_unlock(&lock);
    return 0;
}
void runtime_user_events(void) {
    static unsigned calls;
    pthread_mutex_lock(&lock);
    UserEventCallback callback=user_callback; void *arg=user_callback_arg;
    pthread_mutex_unlock(&lock);
    runtime_profile_prompts();
    if (!callback || ++calls%30) return;
    int login, user;
    while ((user=user_changed(&login))) {
        const int32_t event[2]={login ? 0 : 1,user}; /* LOGIN / LOGOUT */
        callback(event,arg);
    }
}
/* Each user's name is that of the profile in its seat (runtime_profiles.c; the launcher's
 * Player section, GitHub #23, #86, #93): at most 16 bytes of UTF-8, as a PS4 user name. */
static ABI int32_t user_name(int32_t id,char *name,uint64_t size) {
    if (id<USER_ID || id>MAX_USER_ID || !name) return USER_INVALID_ARGUMENT;
    char text[RUNTIME_PROFILE_NAME_SIZE];
    runtime_profile_name(id,text);
    if (strlen(text)+1>size) return (int32_t)0x8096000a; /* BUFFER_TOO_SHORT */
    strcpy(name,text); return 0;
}
static ABI int32_t user_event(int32_t *event) {
    if (!event) return USER_INVALID_ARGUMENT;
    pthread_mutex_lock(&lock);
    int pending=login_event_pending; login_event_pending=0;
    pthread_mutex_unlock(&lock);
    if (pending) { event[0]=0; event[1]=USER_ID; return 0; } /* LOGIN */
    /* Users 2..4 log in and out with their gamepads. */
    int login;
    const int user=user_changed(&login);
    if (!user) return USER_NO_EVENT;
    event[0]=login ? 0 : 1; event[1]=user; /* LOGIN / LOGOUT */
    return 0;
}

/* ---- SystemService ---- */
static int language(void) { const char *v=getenv("EXMBO_LANGUAGE"); return v ? atoi(v) : 1; }
/* The console's enter button (parameter 1000): 1 = cross confirms, 0 = circle. A real PS4 answers
 * per console, not per title (an Asia console reports circle where the West reports cross), so
 * this answer is title-independent. The launcher's Controls -> Menu confirmation (exmbo.ini
 * menu_confirm_swap) arrives as EXMBO_MENU_CONFIRM_SWAP=1 through run.py; unset stays cross, the
 * answer every build gave before the option was wired, so an untouched install does not change.
 * Only the layout the game itself draws and the port's mouse follow it (runtime_menu_pointer.c
 * sends the enter button a click means); the pad bits the game sends to peers are the same either
 * way (runtime_pad.c), so a room may mix both and nobody desyncs (#3). */
static int enter_button(void) {
    return exmbo_menu_circle_confirms(getenv("EXMBO_MENU_CONFIRM_SWAP")) ? 0 : 1;
}
static ABI int32_t system_param(int32_t id,int32_t *value) {
    if (!value) return SYSTEM_PARAMETER;
    switch (id) {
    case 1: *value=language(); break;           /* language (1 = English US, 8 = Russian) */
    case 2: *value=1; break;                    /* date format DD/MM/YYYY */
    case 3: *value=1; break;                    /* 24-hour clock */
#ifdef _WIN32
    case 4: *value=(int32_t)(compat_utc_offset(time(NULL))/60); break;
#else
    case 4: { time_t now=time(NULL); struct tm t; localtime_r(&now,&t); *value=(int32_t)(t.tm_gmtoff/60); break; }
#endif
    case 5: *value=0; break;                    /* summer time */
    case 7: *value=0; break;                    /* parental level off */
    case 1000: *value=enter_button(); break;    /* enter button: 1 = cross, 0 = circle */
    default: fprintf(stderr,"STOP: unsupported system parameter %d\n",id); exit(21);
    }
    return 0;
}
/* System events. One ENTITLEMENT_UPDATE is sent once AppContent is up and add-ons are installed:
 * Diablo III 1.47 lists its add-ons (and so unlocks the Necromancer) only on that event, which a
 * PS4 sends when the licenses are loaded; 1.00 listed them at start on its own. */
#define EVENT_ENTITLEMENT_UPDATE 0x10000003
static int entitlement_event_sent;
static int pending_event(void) {
    pthread_mutex_lock(&lock);
    const int pending=!entitlement_event_sent;
    pthread_mutex_unlock(&lock);
    return pending && runtime_content_addons_ready() ? EVENT_ENTITLEMENT_UPDATE : 0;
}
static ABI int32_t system_status(unsigned char *status) {
    if (!status) return SYSTEM_PARAMETER;
    memset(status,0,12); /* no overlay, foreground, normal CPU mode */
    const int32_t events=pending_event() ? 1 : 0;
    memcpy(status,&events,4); /* event_num */
    return 0;
}
static ABI int32_t system_event(void *event) {
    if (!event) return SYSTEM_PARAMETER;
    const int32_t type=pending_event();
    if (!type) return SYSTEM_NO_EVENT;
    pthread_mutex_lock(&lock); entitlement_event_sent=1; pthread_mutex_unlock(&lock);
    memset(event,0,256);
    memcpy(event,&type,4);
    runtime_dlc_diag_log("event deliver type=0x%x",(unsigned)type);
    note("SystemService: entitlement update event sent (installed add-ons)");
    return 0;
}
static ABI int32_t hide_splash(void) { note("SystemService: splash screen hidden"); return 0; }
static ABI int32_t safe_area(float *info) { if (!info) return SYSTEM_PARAMETER; *info=1.0f; return 0; } /* full screen */
static ABI int32_t disable_music_player(void) { return 0; }
static ABI int32_t launch_browser(void) { note("SystemService: web browser request ignored (offline)"); return 0; }

/* ---- NetCtl / Net / Http / Ssl: no network ---- */
static int32_t net_errno;
static ABI int32_t net_init(void) { return 0; }
static ABI int32_t net_term(void) { return 0; }
static ABI int32_t *net_errno_loc(void) { return &net_errno; }
static ABI int32_t net_pool_create(const char *name,int size,int flags) { (void)name; (void)size; (void)flags; return new_id(); }
static ABI int32_t net_pool_destroy(int id) { (void)id; return 0; }
static ABI int32_t net_unreachable(void) { net_errno=51; return NET_ENETUNREACH; }
static ABI int32_t net_epoll_create(const char *name,int flags) { (void)name; (void)flags; return new_id(); }
static ABI int32_t net_epoll_destroy(int id) { (void)id; return 0; }
static ABI int32_t net_resolver_create(const char *name,int pool,int flags) { (void)name; (void)pool; (void)flags; return new_id(); }
static ABI int32_t net_resolver_destroy(int id) { (void)id; return 0; }
static ABI uint16_t net_htons(uint16_t v) { return htons(v); }
static ABI uint16_t net_ntohs(uint16_t v) { return ntohs(v); }
static ABI uint32_t net_htonl(uint32_t v) { return htonl(v); }
static ABI uint32_t net_ntohl(uint32_t v) { return ntohl(v); }
static ABI int32_t net_pton(int af,const char *src,void *dst) {
    if (af!=2) { net_errno=47; return NET_EINVAL; }
    return inet_pton(AF_INET,src,dst);
}
static ABI const char *net_ntop(int af,const void *src,char *dst,uint32_t size) {
    if (af!=2) { net_errno=47; return NULL; }
    return inet_ntop(AF_INET,src,dst,size);
}
static ABI int32_t netctl_state(int32_t *state) { if (!state) return NET_CTL_INVALID_ADDR; *state=0; return 0; }
static ABI int32_t netctl_info(int code,void *info) { (void)code; (void)info; return NET_CTL_NOT_CONNECTED; }
static ABI int32_t netctl_register(void *cb,void *arg,int32_t *cid) { (void)cb; (void)arg; if (!cid) return NET_CTL_INVALID_ADDR; *cid=new_id(); return 0; }
static ABI int32_t netctl_check(void) { return 0; }
static ABI int32_t netctl_unregister(int cid) { (void)cid; return 0; }
static ABI int32_t netctl_nat(uint32_t *info) {
    if (!info) return NET_CTL_INVALID_ADDR;
    info[1]=0; info[2]=3; info[3]=0; /* stun failed, NAT type 3, no mapped address */
    return 0;
}
static ABI int32_t lib_init_id(void) { return new_id(); }
static ABI int32_t ok_void(void) { return 0; }
static ABI int32_t http_fail(void) { return HTTP_NETWORK; }
/* Objects are created so setup code proceeds; any transfer fails as unplugged. */
static ABI int32_t http_object(void) { return new_id(); }
static ABI int32_t http_epoll(int32_t ctx,void **handle) {
    (void)ctx;
    if (!handle) return (int32_t)0x80431077; /* HTTP INVALID_VALUE */
    *handle=(void *)(uintptr_t)(0x100+new_id()); return 0;
}
static ABI int32_t http_wait(void *handle,void *events,int32_t max,int64_t timeout) {
    (void)handle; (void)events; (void)max;
#ifdef _WIN32
    if (timeout>0) compat_sleep_ns((uint64_t)timeout*1000);
#else
    if (timeout>0) { struct timespec t={timeout/1000000,(timeout%1000000)*1000}; nanosleep(&t,NULL); }
#endif
    return 0; /* no events: nothing is in flight */
}

/* ---- NP (PSN): signed out ---- */
static ABI int32_t np_state(int32_t user,int32_t *state) {
    if (!state) return NP_INVALID_ARGUMENT;
    (void)user; *state=1; /* SIGNED_OUT */
    return 0;
}
static ABI int32_t np_signed_out(void) { return NP_SIGNED_OUT; }
static ABI int32_t np_register(void *cb,void *arg) { (void)cb; (void)arg; return new_id(); }
static ABI void np_register_void(void *cb,void *arg) { (void)cb; (void)arg; }
static ABI int32_t np_request(const void *param) { (void)param; return new_id(); }
static ABI int32_t np_request_ctx(int32_t ctx,const void *param) { (void)ctx; (void)param; return new_id(); }
static ABI int32_t np_poll(int32_t request,int32_t *result) { (void)request; if (result) *result=NP_SIGNED_OUT; return 0; }
static ABI int32_t np_compare(const void *a,const void *b) {
    if (!a || !b) return NP_INVALID_ARGUMENT;
    return memcmp(a,b,16) ? (int32_t)0x80550609 : 0; /* NP_UTIL NOT_MATCH */
}

/* ---- Voice chat: ports exist, carry no audio ---- */
static ABI int32_t voice_port(void *param,uint32_t *port) { (void)param; if (!port) return (int32_t)0x8029000b; *port=(uint32_t)new_id(); return 0; }
static ABI int32_t voice_read(uint32_t port,void *data,uint32_t *size) { (void)port; (void)data; if (size) *size=0; return 0; }
static ABI int32_t voice_write(uint32_t port,const void *data,uint32_t *size) { (void)port; (void)data; (void)size; return 0; }
static ABI int32_t voice_info(uint32_t port,uint32_t *info) {
    (void)port;
    if (!info) return (int32_t)0x8029000b;
    memset(info,0,40); /* type, state=unconnected, no bytes available */
    return 0;
}

/* ---- Common dialogs: nothing is displayed; an opened dialog finishes. ---- */
typedef struct { const char *name; int initialized, status; uint32_t button; } Dialog;
static Dialog dialogs[]={{"CommonDialog",0,0,0},{"MsgDialog",0,0,0},{"SaveDataDialog",0,0,0},
                         {"NpProfileDialog",0,0,0},{"NpCommerceDialog",0,0,0},{"ImeDialog",0,0,0}};
#define DIALOG_RUNNING 2
#define DIALOG_FINISHED 3
#define DIALOG_NOT_FINISHED ((int32_t)0x80B80005)
#define DIALOG_PARAM_INVALID ((int32_t)0x80B8000A)
#define DIALOG_NOT_RUNNING ((int32_t)0x80B8000B)
#define DIALOG_ARG_NULL ((int32_t)0x80B8000D)
#define DIALOG_NOT_SUPPORTED ((int32_t)0x80B8000F)
static ABI int32_t common_init(void) { return 0; }
static int32_t dialog_init(int i) {
    if (dialogs[i].initialized) return (int32_t)0x80B80004;
    dialogs[i].initialized=1; dialogs[i].status=1; return 0;
}
static int32_t dialog_open(int i) {
    if (!dialogs[i].initialized) return DIALOG_NOT_INITIALIZED;
    printf("Runtime: %s opened; completed immediately (no dialog UI yet)\n",dialogs[i].name);
    dialogs[i].status=DIALOG_FINISHED; dialogs[i].button=1; return 0; /* OK / YES */
}
/* A progress bar shows the game's own work: it runs until the game closes it. */
static int32_t dialog_open_progress(int i) {
    if (!dialogs[i].initialized) return DIALOG_NOT_INITIALIZED;
    printf("Runtime: %s progress bar opened (runs until closed)\n",dialogs[i].name);
    dialogs[i].status=DIALOG_RUNNING; dialogs[i].button=0; return 0;
}
static int32_t dialog_close(int i) {
    if (dialogs[i].status!=DIALOG_RUNNING) return DIALOG_NOT_RUNNING;
    dialogs[i].status=DIALOG_FINISHED; return 0;
}
static int32_t dialog_progress(int i, uint32_t target) {
    if (dialogs[i].status!=DIALOG_RUNNING) return DIALOG_NOT_RUNNING;
    return target ? DIALOG_PARAM_INVALID : 0;
}
/* Result: result (OK), button, reserved; SaveDataDialog's begins with the mode. */
static int32_t dialog_result(int i, unsigned char *out, size_t offset) {
    if (dialogs[i].status!=DIALOG_FINISHED) return DIALOG_NOT_FINISHED;
    if (!out) return DIALOG_ARG_NULL;
    uint32_t values[2]={0,dialogs[i].button};
    memcpy(out+offset,values,8);
    return 0;
}
static int32_t dialog_status(int i) { return dialogs[i].status; }
static int32_t dialog_term(int i) {
    if (!dialogs[i].initialized) return DIALOG_NOT_INITIALIZED;
    dialogs[i].initialized=0; dialogs[i].status=0; return 0;
}
#define DIALOG(tag,i) \
    static ABI int32_t tag##_init(void) { return dialog_init(i); } \
    static ABI int32_t tag##_open(const void *p) { (void)p; return dialog_open(i); } \
    static ABI int32_t tag##_status(void) { return dialog_status(i); } \
    static ABI int32_t tag##_term(void) { return dialog_term(i); }
DIALOG(profile,3)
/* Commerce dialog: same generic state machine, plus opt-in call/result records. The game
 * tries this path for store/entitlement content; the records show whether it is reached and
 * what the offline stub answers, without changing any return value. */
static ABI int32_t commerce_init(void) {
    const int32_t r=dialog_init(4);
    runtime_dlc_diag_log("commerce sceNpCommerceDialogInitialize result=0x%08x",(unsigned)r);
    return r;
}
static ABI int32_t commerce_open(const void *p) {
    (void)p;
    const int32_t r=dialog_open(4);
    runtime_dlc_diag_log("commerce sceNpCommerceDialogOpen result=0x%08x",(unsigned)r);
    return r;
}
static ABI int32_t commerce_status(void) {
    const int32_t r=dialog_status(4);
    runtime_dlc_diag_log("commerce sceNpCommerceDialogUpdateStatus status=%d",(int)r);
    return r;
}
static ABI int32_t commerce_term(void) {
    const int32_t r=dialog_term(4);
    runtime_dlc_diag_log("commerce sceNpCommerceDialogTerminate result=0x%08x",(unsigned)r);
    return r;
}
/* ---- PSN sign-in dialog (sceSigninDialog) ----
 * MAXIBOOST ON opens this dialog to make sure the user is signed in to PSN. The generic
 * runtime_extra.c fallback answered sceSigninDialogOpen with COMMON_DIALOG_NOT_AVAILABLE
 * (0x80B80001); the game's online init treats a negative Open as "sign-in failed" (its state
 * becomes 3), then reports the sign-in result as 1 ("not signed in"), which is the OFFLINE
 * status that makes Player Match answer "Server communication failed." before matching.
 *
 * The dialog now has the same shape as the system one: a 16-byte open parameter
 * (size=16, user id, reserved) and a 16-byte result (state, user id, reserved), status
 * 0 none / 1 initialized / 2 running / 3 finished, and Close/Terminate. The result is captured
 * once, when UpdateStatus finishes the dialog, from the module's real authenticated-user query
 * (NpHandler::IsPsnSignedIn -> shadNet ShadNetClient::IsAuthenticated). Loading the module or
 * being online is not enough: a logged-out user, an unreachable server, or a refused password
 * all make that query return false and the dialog reports 1 ("not signed in"), never 0. */
typedef struct { uint32_t size; int32_t user_id; uint32_t reserved[2]; } SigninDialogParam;
typedef struct { int32_t result; int32_t reserved[3]; } SigninDialogResult;
_Static_assert(sizeof(SigninDialogParam)==16,"OrbisSigninDialogParam is 16 bytes");
_Static_assert(sizeof(SigninDialogResult)==16,"OrbisSigninDialogResult is 16 bytes");
#define SIGNIN_ALREADY_INITIALIZED ((int32_t)0x80B80004)
static pthread_mutex_t signin_mutex=PTHREAD_MUTEX_INITIALIZER;
static int signin_initialized, signin_state_value, signin_user_id, signin_result_value;
static ABI int32_t signin_init(void) {
    pthread_mutex_lock(&signin_mutex);
    if (signin_initialized) {
        pthread_mutex_unlock(&signin_mutex);
        return SIGNIN_ALREADY_INITIALIZED;
    }
    signin_initialized=1; signin_state_value=1; signin_user_id=0; signin_result_value=1;
    pthread_mutex_unlock(&signin_mutex);
    return 0;
}
static ABI int32_t signin_open(const void *param) {
    if (!param) return DIALOG_ARG_NULL;
    uint32_t size=0; int32_t user_id=0;
    memcpy(&size,param,sizeof(size));
    if (size!=sizeof(SigninDialogParam)) return DIALOG_PARAM_INVALID;
    memcpy(&user_id,(const char *)param+sizeof(size),sizeof(user_id));
    pthread_mutex_lock(&signin_mutex);
    if (!signin_initialized) {
        pthread_mutex_unlock(&signin_mutex);
        return DIALOG_NOT_INITIALIZED;
    }
    signin_user_id=user_id; signin_result_value=1; signin_state_value=DIALOG_RUNNING;
    pthread_mutex_unlock(&signin_mutex);
    return 0;
}
/* UpdateStatus advances the dialog; GetStatus reports it without mutating. The authenticated
 * state is sampled once, as the dialog completes, so GetResult cannot see a later reconnect or
 * logout change the answer under the game. */
static ABI int32_t signin_update_status(void) {
    pthread_mutex_lock(&signin_mutex);
    if (!signin_initialized) {
        pthread_mutex_unlock(&signin_mutex);
        return DIALOG_NOT_INITIALIZED;
    }
    if (signin_state_value==DIALOG_RUNNING) {
        signin_result_value=runtime_net_online_user_authenticated(signin_user_id) ? 0 : 1;
        signin_state_value=DIALOG_FINISHED;
        printf("Runtime: PSN sign-in for user %d: %s\n",signin_user_id,
               signin_result_value ? "not signed in" : "signed in");
    }
    const int32_t status=signin_state_value;
    pthread_mutex_unlock(&signin_mutex);
    return status;
}
static ABI int32_t signin_get_status(void) {
    pthread_mutex_lock(&signin_mutex);
    const int32_t status=signin_initialized ? signin_state_value : DIALOG_NOT_INITIALIZED;
    pthread_mutex_unlock(&signin_mutex);
    return status;
}
static ABI int32_t signin_result(void *out) {
    if (!out) return DIALOG_ARG_NULL;
    pthread_mutex_lock(&signin_mutex);
    if (!signin_initialized) {
        pthread_mutex_unlock(&signin_mutex);
        return DIALOG_NOT_INITIALIZED;
    }
    if (signin_state_value!=DIALOG_FINISHED) {
        pthread_mutex_unlock(&signin_mutex);
        return DIALOG_NOT_FINISHED;
    }
    SigninDialogResult result={signin_result_value,{0,0,0}};
    memcpy(out,&result,sizeof(result)); /* initialize the whole 16-byte output */
    pthread_mutex_unlock(&signin_mutex);
    return 0;
}
static ABI int32_t signin_close(void) {
    pthread_mutex_lock(&signin_mutex);
    if (!signin_initialized) {
        pthread_mutex_unlock(&signin_mutex);
        return DIALOG_NOT_INITIALIZED;
    }
    if (signin_state_value!=DIALOG_RUNNING && signin_state_value!=DIALOG_FINISHED) {
        pthread_mutex_unlock(&signin_mutex);
        return DIALOG_NOT_RUNNING;
    }
    signin_state_value=1; /* closed; the result stays until Open/Terminate */
    pthread_mutex_unlock(&signin_mutex);
    return 0;
}
static ABI int32_t signin_term(void) {
    pthread_mutex_lock(&signin_mutex);
    if (!signin_initialized) {
        pthread_mutex_unlock(&signin_mutex);
        return DIALOG_NOT_INITIALIZED;
    }
    signin_initialized=0; signin_state_value=0; signin_user_id=0; signin_result_value=1;
    pthread_mutex_unlock(&signin_mutex);
    return 0;
}
/* OrbisMsgDialogParam: BaseParam (48 bytes), size, mode (2 = progress bar).
 * OrbisSaveDataDialogParam: BaseParam, int32 size, mode (5 = progress bar). */
static int32_t dialog_open_mode(int i, const unsigned char *param, size_t mode_offset, uint32_t progress_mode) {
    if (!param) return DIALOG_ARG_NULL;
    uint32_t mode; memcpy(&mode,param+mode_offset,4);
    return mode==progress_mode ? dialog_open_progress(i) : dialog_open(i);
}
static ABI int32_t msg_init(void) { return dialog_init(1); }
static ABI int32_t msg_open(const unsigned char *p) { return dialog_open_mode(1,p,56,2); }
static ABI int32_t msg_status(void) { return dialog_status(1); }
static ABI int32_t msg_term(void) { return dialog_term(1); }
static ABI int32_t msg_close(void) { return dialog_close(1); }
static ABI int32_t msg_progress(uint32_t target, uint32_t value) { (void)value; return dialog_progress(1,target); }
static ABI int32_t msg_result(unsigned char *out) { return dialog_result(1,out,0); }
/* SaveDataDialog. OrbisSaveDataDialogParam: BaseParam (48), size, mode @52, dispType @56,
 * animParam @64, items @72, ..., userData @112. SaveDialogItems: userId @0, titleId @8,
 * dirName @16 (32-byte names), dirNameNum @24, newItem @32 (title @0), focusPos @40.
 * A list (mode 1) is shown for the player to choose; every other mode answers for the
 * first listed save. The result names the chosen save ("" = the new item). */
#define SAVE_MODE_LIST 1
#define SAVE_RESULT_CANCELED 1
static struct {
    uint32_t mode, result;
    void *user_data;
    char dirs[32][32];
    int dir_count, has_new, choosing;
} save_dialog;
static char save_labels[33][200], save_icons[33][720];
static void save_label(char *out, size_t size, const char *dir) {
    unsigned char param[RUNTIME_SAVE_PARAM_SIZE];
    if (runtime_savedata_param(USER_ID,dir,param)) { snprintf(out,size,"%s",dir); return; }
    int64_t mtime; memcpy(&mtime,param+1288,8);
    time_t t=(time_t)mtime; struct tm tm;
#ifdef _WIN32
    localtime_s(&tm,&t);
#else
    localtime_r(&t,&tm);
#endif
    char when[32]; strftime(when,sizeof(when),"%Y-%m-%d %H:%M",&tm);
    const char *title=(const char *)param, *subtitle=(const char *)param+128;
    /* Title, subtitle and date on their own lines, beside the save's picture. */
    snprintf(out,size,"%.60s\n%.60s%s%s",title[0] ? title : dir,subtitle,subtitle[0] ? "\n" : "",when);
}
static ABI int32_t save_init(void) { return dialog_init(2); }
static ABI int32_t save_open(const unsigned char *p) {
    if (!p) return DIALOG_ARG_NULL;
    if (!dialogs[2].initialized) return DIALOG_NOT_INITIALIZED;
    runtime_profile_yield(); /* a joining player's profile list gives the overlay to the game */
    memset(&save_dialog,0,sizeof(save_dialog));
    memcpy(&save_dialog.mode,p+52,4);
    memcpy(&save_dialog.user_data,p+112,8);
    const unsigned char *items; memcpy(&items,p+72,8);
    if (items) {
        const char *dirs; uint32_t count; const void *new_item;
        memcpy(&dirs,items+16,8); memcpy(&count,items+24,4); memcpy(&new_item,items+32,8);
        for (uint32_t i=0;dirs && i<count && save_dialog.dir_count<32;++i)
            if (dirs[i*32]) memcpy(save_dialog.dirs[save_dialog.dir_count++],dirs+i*32,31);
        save_dialog.has_new=new_item!=NULL;
    }
    if (save_dialog.mode!=SAVE_MODE_LIST) {
        uint32_t disp; memcpy(&disp,p+56,4);
        const unsigned char *user_msg, *sys_msg; memcpy(&user_msg,p+80,8); memcpy(&sys_msg,p+88,8);
        uint32_t buttons=0, msg_type=0; const char *text=NULL;
        if (save_dialog.mode==2 && user_msg) { memcpy(&buttons,user_msg,4); memcpy(&msg_type,user_msg+4,4); memcpy(&text,user_msg+8,8); }
        if (save_dialog.mode==3 && sys_msg) memcpy(&msg_type,sys_msg,4);
        printf("Runtime: SaveDataDialog mode %u, type %u, message type %u, buttons %u, dirs %d%s%s: %.120s\n",
               save_dialog.mode,disp,msg_type,buttons,save_dialog.dir_count,save_dialog.dir_count ? " first " : "",
               save_dialog.dir_count ? save_dialog.dirs[0] : "",text ? text : "");
        return dialog_open_mode(2,p,52,5);
    }
    const char *labels[33], *icons[33]; int n=0;
    if (save_dialog.has_new) { snprintf(save_labels[n],sizeof(save_labels[n]),"New save"); labels[n]=save_labels[n]; icons[n]=NULL; ++n; }
    for (int i=0;i<save_dialog.dir_count;++i) {
        save_label(save_labels[n],sizeof(save_labels[n]),save_dialog.dirs[i]); labels[n]=save_labels[n];
        icons[n]=runtime_savedata_icon(USER_ID,save_dialog.dirs[i],save_icons[n],sizeof(save_icons[n])) ? NULL : save_icons[n];
        ++n;
    }
    uint32_t type; memcpy(&type,p+56,4);
    const char *title=type==1 ? "Save game" : type==2 ? "Load game" : "Delete save";
    if (!n || !exmbogpu_choice_begin(title,labels,icons,n,0,0)) {
        printf("Runtime: SaveDataDialog list (%s): %s\n",title,n ? "no window, cancelled" : "no saves, cancelled");
        save_dialog.result=SAVE_RESULT_CANCELED;
        dialogs[2].status=DIALOG_FINISHED; dialogs[2].button=0;
        return 0;
    }
    printf("Runtime: SaveDataDialog list (%s): %d entries shown\n",title,n);
    save_dialog.choosing=1;
    dialogs[2].status=DIALOG_RUNNING;
    return 0;
}
static ABI int32_t save_status(void) {
    if (save_dialog.choosing) {
        int choice=exmbogpu_choice_poll();
        if (choice!=-1) {
            save_dialog.choosing=0;
            dialogs[2].status=DIALOG_FINISHED;
            if (choice<0) { save_dialog.result=SAVE_RESULT_CANCELED; dialogs[2].button=0; }
            else {
                int dir=choice-save_dialog.has_new;
                /* The chosen save goes first; the new item has no name. */
                if (dir>=0) memcpy(save_dialog.dirs[0],save_dialog.dirs[dir],32);
                else save_dialog.dirs[0][0]=0;
                save_dialog.dir_count=dir>=0 || save_dialog.dir_count ? 1 : 0;
                dialogs[2].button=1;
            }
            printf("Runtime: SaveDataDialog list: %s%s\n",choice<0 ? "cancelled" : "chose ",
                   choice<0 ? "" : save_dialog.dirs[0][0] ? save_dialog.dirs[0] : "new save");
        }
    }
    return dialog_status(2);
}
static ABI int32_t save_term(void) { return dialog_term(2); }
static ABI int32_t save_close(void) { return dialog_close(2); }
static ABI int32_t save_progress(uint32_t target, uint32_t rate) { (void)rate; return dialog_progress(2,target); }
/* OrbisSaveDataDialogResult: mode, result, buttonId, dirName* @16, param* @24, userData @32. */
static ABI int32_t save_result(unsigned char *out) {
    int32_t r=dialog_result(2,out,4);
    if (r) return r;
    memcpy(out,&save_dialog.mode,4);
    memcpy(out+4,&save_dialog.result,4);
    char *dir; unsigned char *param;
    memcpy(&dir,out+16,8); memcpy(&param,out+24,8);
    const char *name=save_dialog.dir_count && !save_dialog.result ? save_dialog.dirs[0] : "";
    if (dir) { memset(dir,0,32); memcpy(dir,name,strnlen(name,31)); }
    if (param && name[0]) runtime_savedata_param(USER_ID,name,param);
    memcpy(out+32,&save_dialog.user_data,8);
    return 0;
}
static ABI int32_t save_ready(void) { return 1; }
static ABI int32_t profile_result(void *result) { if (result) memset(result,0,4); return 0; }
/* ImeDialog: text typed on the keyboard into the game window (title bar shows it).
 * OrbisImeDialogParam: user, type, languages(8), enter label, method, filter,
 * option, max length, char16 buffer, position, alignment, placeholder, title. */
typedef struct {
    int32_t user; uint32_t type; uint64_t languages; uint32_t enter_label, input_method;
    void *filter; uint32_t option, max_length; uint16_t *buffer;
    float x, y; uint32_t halign, valign; const uint16_t *placeholder, *title; int8_t reserved[16];
} ImeParam;
static struct { int running, finished, end_status; uint16_t *buffer; uint32_t max_length; } ime;
static size_t utf16_to_utf8(const uint16_t *in, size_t limit, char *out, size_t size) {
    size_t n=0;
    for (size_t i=0; in && i<limit && in[i] && n+4<size; ++i) {
        uint32_t c=in[i];
        if (c>=0xD800 && c<0xDC00 && i+1<limit && in[i+1]>=0xDC00 && in[i+1]<0xE000) { c=0x10000+((c-0xD800)<<10)+(in[i+1]-0xDC00); ++i; }
        if (c<0x80) out[n++]=(char)c;
        else if (c<0x800) { out[n++]=(char)(0xC0|c>>6); out[n++]=(char)(0x80|(c&63)); }
        else if (c<0x10000) { out[n++]=(char)(0xE0|c>>12); out[n++]=(char)(0x80|((c>>6)&63)); out[n++]=(char)(0x80|(c&63)); }
        else { out[n++]=(char)(0xF0|c>>18); out[n++]=(char)(0x80|((c>>12)&63)); out[n++]=(char)(0x80|((c>>6)&63)); out[n++]=(char)(0x80|(c&63)); }
    }
    out[n]=0; return n;
}
static void utf8_to_utf16(const char *in, uint16_t *out, uint32_t max) {
    uint32_t n=0;
    for (const unsigned char *p=(const unsigned char *)in; *p && n<max;) {
        uint32_t c; int extra;
        if (*p<0x80) { c=*p; extra=0; } else if ((*p&0xE0)==0xC0) { c=*p&31; extra=1; }
        else if ((*p&0xF0)==0xE0) { c=*p&15; extra=2; } else { c=*p&7; extra=3; }
        ++p;
        for (int k=0;k<extra && (*p&0xC0)==0x80;++k) c=(c<<6)|(*p++&63);
        if (c>=0x10000) { if (n+2>max) break; c-=0x10000; out[n++]=(uint16_t)(0xD800+(c>>10)); out[n++]=(uint16_t)(0xDC00+(c&1023)); }
        else out[n++]=(uint16_t)c;
    }
    out[n<max ? n : max]=0;
}
static void ime_complete(int end_status, const char *text) {
    if (!end_status && ime.buffer && ime.max_length) utf8_to_utf16(text,ime.buffer,ime.max_length);
    ime.end_status=end_status; ime.finished=1; ime.running=0;
    printf("Runtime: ImeDialog %s%s%s\n",end_status ? "cancelled" : "text: ",end_status ? "" : text,"");
}
static ABI int32_t ime_init(const ImeParam *param, const void *extended) {
    (void)extended;
    if (!param || !param->buffer || !param->max_length) return (int32_t)0x80BC0004; /* IME INVALID_ADDRESS */
    if (ime.running) return (int32_t)0x80BC0003;                                  /* BUSY */
    runtime_profile_yield();
    memset(&ime,0,sizeof(ime));
    ime.buffer=param->buffer; ime.max_length=param->max_length; ime.running=1;
    char initial[512], prompt[256];
    utf16_to_utf8(param->buffer,param->max_length,initial,sizeof(initial));
    utf16_to_utf8(param->title,128,prompt,sizeof(prompt));
    const char *preset=getenv("EXMBO_IME_TEXT");
    if (preset) { ime_complete(0,preset); return 0; }
    /* An empty field starts with the user name: a controller alone can accept it (the port
     * has no on-screen keyboard). */
    char name[RUNTIME_PROFILE_NAME_SIZE];
    runtime_profile_name(param->user>=USER_ID && param->user<=MAX_USER_ID ? param->user : USER_ID,name);
    const char *start=initial[0] ? initial : name;
    if (!exmbogpu_text_input_begin(start,prompt[0] ? prompt : "Text")) ime_complete(0,start);
    else printf("Runtime: ImeDialog opened: shown on screen; keyboard Enter or Cross accepts, Esc or Circle cancels\n");
    return 0;
}
static ABI int32_t ime_status(void) {
    if (ime.running) {
        char text[512];
        int state=exmbogpu_text_input_poll(text,sizeof(text));
        if (state) ime_complete(state==1 ? 0 : 1,text);
    }
    return ime.running ? 1 : ime.finished ? 2 : 0; /* Running / Finished / None */
}
static ABI int32_t ime_result(uint32_t *result) {
    if (!ime.finished) return (int32_t)0x80BC0101; /* DIALOG NOT_FINISHED */
    if (result) *result=(uint32_t)ime.end_status;
    return 0;
}
static ABI int32_t ime_term(void) { memset(&ime,0,sizeof(ime)); return 0; }
int runtime_dialog_busy(void) { return save_dialog.choosing || ime.running; }

/* ---- Trophies: unlocks are kept in <user>/trophies.txt ("id unix-time" per line; older files
 * have the id alone) and shown on screen.
 * The names come from the port's list (EXMBO_TROPHY_LIST: run.py writes out/trophies.tsv from
 * <data-dir>/trophies/<TITLE_ID>.json, "id<TAB>tier<TAB>group<TAB>name" per line): the game's own
 * texts (TROPCONF.ESFM) need Sony's trophy key. As on a PS4, the platinum comes by itself once
 * every other trophy of its group is unlocked. ---- */
static uint32_t trophy_flags[4]; /* SceNpTrophyFlagArray: trophy n is bit n%32 of word n/32 */
static int trophies_loaded, trophy_count;
static char trophy_path[1024];
static struct { char name[96]; char tier; int group; } trophy_list[128]; /* tier 0: not listed */
/* Reads the unlocks and counts the trophies (one TROPnnn.PNG icon each in trophy00.trp); lock held. */
static void trophies_load(void) {
    if (trophies_loaded) return;
    trophies_loaded=1;
    snprintf(trophy_path,sizeof(trophy_path),"%s/trophies.txt",runtime_file_user_dir()); runtime_host_path(trophy_path);
    FILE *file=fopen(trophy_path,"r");
    char row[64];
    for (int id; file && fgets(row,sizeof(row),file);)
        if (sscanf(row,"%d",&id)==1 && id>=0 && id<128) trophy_flags[id/32]|=1u<<id%32;
    if (file) fclose(file);
    const char *list=getenv("EXMBO_TROPHY_LIST");
    FILE *names=list && *list ? fopen(list,"r") : NULL;
    char line[512];
    while (names && fgets(line,sizeof(line),names)) {
        int id, group; char tier[16], name[sizeof(trophy_list[0].name)];
        line[strcspn(line,"\r\n")]=0;
        if (sscanf(line,"%d\t%15[^\t]\t%d\t%95[^\t]",&id,tier,&group,name)!=4 || id<0 || id>=128) continue;
        snprintf(trophy_list[id].name,sizeof(trophy_list[id].name),"%s",name);
        trophy_list[id].tier=tier[0]; trophy_list[id].group=group; /* p g s b */
    }
    if (names) fclose(names);
    static unsigned char trp[0x60+256*64];
    const int fd=(int)runtime_file_open("/app0/sce_sys/trophy/trophy00.trp",0,0);
    if (fd<0) return;
    const int64_t size=runtime_file_read(fd,trp,sizeof(trp));
    runtime_file_close(fd);
    const uint32_t entries=(uint32_t)trp[0x10]<<24|trp[0x11]<<16|trp[0x12]<<8|trp[0x13];
    for (uint32_t i=0; i<entries && 0x60+(i+1)*64<=(uint64_t)(size>0 ? size : 0); ++i) {
        const char *name=(const char *)trp+0x60+i*64;
        if (!strncmp(name,"TROP",4) && !strncmp(name+7,".PNG",5)) ++trophy_count;
    }
}

static ABI int32_t trophy_unlock(int32_t ctx,int32_t handle,int32_t id,int32_t *platinum);
/* Development aid: EXMBO_TROPHY_TEST="id,id..." unlocks those trophies 20 s after the game opens
 * its trophies, to see the notices without playing up to them (they are recorded like real ones). */
static void *trophy_test(void *arg) {
    (void)arg;
    struct timespec wait={20,0}; nanosleep(&wait,NULL);
    const char *list=getenv("EXMBO_TROPHY_TEST");
    for (char *end; list && *list; list=*end ? end+1 : end) {
        const long id=strtol(list,&end,10);
        if (end==list) break;
        int32_t platinum;
        trophy_unlock(0,0,(int32_t)id,&platinum);
    }
    return NULL;
}
static ABI int32_t trophy_context(int32_t *ctx,int32_t user,uint32_t label,uint64_t options) {
    (void)user; (void)label; (void)options;
    if (!ctx) return TROPHY_INVALID;
    *ctx=new_id();
    printf("Runtime: trophy context %d created\n",*ctx);
    static int testing;
    pthread_t thread;
    if (!testing++ && getenv("EXMBO_TROPHY_TEST") && !pthread_create(&thread,NULL,trophy_test,NULL)) pthread_detach(thread);
    return 0;
}
static ABI int32_t trophy_handle(int32_t *handle) { if (!handle) return TROPHY_INVALID; *handle=new_id(); return 0; }
static ABI int32_t trophy_register(int32_t ctx,int32_t handle,uint64_t options) { (void)ctx; (void)handle; (void)options; return 0; }
static int trophy_has(int id) { return (trophy_flags[id/32]>>id%32)&1; }
/* Records an unlock; lock held. */
static void trophy_record(int id) {
    trophy_flags[id/32]|=1u<<id%32;
    FILE *file=fopen(trophy_path,"a");
    /* The unlock time (Unix seconds) after the id: trophy trackers show it (GitHub #3). */
    if (file) { fprintf(file,"%d %lld\n",id,(long long)time(NULL)); fclose(file); }
}
/* The platinum of id's group when id completed it (every other listed trophy of the group is
 * unlocked and the platinum is not yet), else -1; lock held. */
static int trophy_platinum_earned(int id) {
    if (!trophy_list[id].tier) return -1;
    int platinum=-1;
    for (int i=0; i<128; ++i) {
        if (!trophy_list[i].tier || trophy_list[i].group!=trophy_list[id].group) continue;
        if (trophy_list[i].tier=='p') platinum=i;
        else if (!trophy_has(i)) return -1;
    }
    return platinum>=0 && !trophy_has(platinum) ? platinum : -1;
}
/* "Trophy unlocked · Bronze" and the name on the next line, in the game's language (English names:
 * the list has the PS4's English texts). */
static void trophy_notice(int id) {
    static const struct { int lang; const char *head, *tiers[4]; } words[]={
        {17,"Troféu desbloqueado",{"Platina","Ouro","Prata","Bronze"}},
        {7,"Troféu desbloqueado",{"Platina","Ouro","Prata","Bronze"}},
        {3,"Trofeo desbloqueado",{"Platino","Oro","Plata","Bronce"}},
        {20,"Trofeo desbloqueado",{"Platino","Oro","Plata","Bronce"}},
        {2,"Trophée débloqué",{"Platine","Or","Argent","Bronze"}},
        {4,"Trophäe freigeschaltet",{"Platin","Gold","Silber","Bronze"}},
        {5,"Trofeo sbloccato",{"Platino","Oro","Argento","Bronzo"}},
        {16,"Trofeum odblokowane",{"Platyna","Złoto","Srebro","Brąz"}},
        {8,"Трофей получен",{"Платина","Золото","Серебро","Бронза"}},
    };
    const char *head="Trophy unlocked", *tiers[4]={"Platinum","Gold","Silver","Bronze"};
    for (size_t i=0; i<sizeof(words)/sizeof(words[0]); ++i)
        if (words[i].lang==language()) { head=words[i].head; memcpy(tiers,words[i].tiers,sizeof(tiers)); }
    const char *tier=NULL;
    switch (trophy_list[id].tier) {
    case 'p': tier=tiers[0]; break; case 'g': tier=tiers[1]; break;
    case 's': tier=tiers[2]; break; case 'b': tier=tiers[3]; break;
    }
    char text[256];
    if (trophy_list[id].name[0]) snprintf(text,sizeof(text),"%s · %s\n%s",head,tier ? tier : "?",trophy_list[id].name);
    else snprintf(text,sizeof(text),"%s (%d)",head,id);
    exmbogpu_notice(text);
}
static ABI int32_t trophy_unlock(int32_t ctx,int32_t handle,int32_t id,int32_t *platinum) {
    (void)ctx; (void)handle;
    if (platinum) *platinum=-1;
    if (id<0 || id>=128) return TROPHY_INVALID_ID;
    pthread_mutex_lock(&lock);
    trophies_load();
    const int unlocked=trophy_has(id);
    int earned=-1;
    if (!unlocked) {
        trophy_record(id);
        earned=trophy_platinum_earned(id);
        if (earned>=0) trophy_record(earned);
    }
    pthread_mutex_unlock(&lock);
    if (unlocked) return TROPHY_ALREADY_UNLOCKED;
    printf("Runtime: trophy %d unlocked%s%s\n",id,trophy_list[id].name[0] ? ": " : "",trophy_list[id].name);
    trophy_notice(id);
    if (earned>=0) {
        printf("Runtime: trophy %d unlocked (platinum)\n",earned);
        trophy_notice(earned);
        if (platinum) *platinum=earned;
    }
    return 0;
}
static ABI int32_t trophy_game_info(int32_t ctx,int32_t handle,void *details,void *data) {
    (void)ctx; (void)handle;
    if (details) { uint64_t size; memcpy(&size,details,8); memset((char *)details+8,0,size>8 && size<4096 ? size-8 : 0); }
    if (data) { uint64_t size; memcpy(&size,data,8); memset((char *)data+8,0,size>8 && size<4096 ? size-8 : 0); }
    return 0;
}
static ABI int32_t trophy_info(int32_t ctx,int32_t handle,int32_t id,void *details,void *data) {
    (void)id; return trophy_game_info(ctx,handle,details,data);
}
/* The saved unlocks; count is the number of trophies in the game. */
static ABI int32_t trophy_unlock_state(int32_t ctx,int32_t handle,uint32_t *flags,uint32_t *count) {
    if (!flags || !count) return TROPHY_INVALID;
    if (ctx<=0 || handle<=0) return TROPHY_INVALID;
    pthread_mutex_lock(&lock);
    trophies_load();
    memcpy(flags,trophy_flags,16); *count=(uint32_t)trophy_count;
    static int told;
    int listed=0, unlocked=0;
    for (int i=0; i<128; ++i) { listed+=trophy_list[i].tier!=0; unlocked+=trophy_has(i); }
    pthread_mutex_unlock(&lock);
    if (!told++) printf("Runtime: trophies: %d in the game, %d named, %d unlocked\n",trophy_count,listed,unlocked);
    return 0;
}
static ABI int32_t trophy_release(int32_t id) { return id>0 ? 0 : TROPHY_INVALID; }

/* ---- PlayGo: fully installed package ---- */
static int playgo_handle, playgo_chunks=-1;
/* Language mask: language n is bit 63-n; it starts as the system language. */
static uint64_t playgo_languages;
static ABI int32_t playgo_init(const void *params) {
    (void)params;
    playgo_languages=language()>=0 && language()<48 ? UINT64_C(1)<<(63-language()) : 0;
    int fd=(int)runtime_file_open("/app0/sce_sys/playgo-chunk.dat",0,0);
    unsigned char header[12];
    playgo_chunks=1;
    if (fd>=0) {
        if (runtime_file_read(fd,header,sizeof(header))==sizeof(header)) playgo_chunks=header[10]|header[11]<<8;
        runtime_file_close(fd);
    }
    printf("Runtime: PlayGo initialized; %d chunks, all installed locally\n",playgo_chunks);
    return 0;
}
static ABI int32_t playgo_open(int32_t *handle,const void *param) {
    (void)param;
    if (!handle) return PLAYGO_BAD_POINTER;
    playgo_handle=1; *handle=1; return 0;
}
static ABI int32_t playgo_chunk_ids(int32_t handle,uint16_t *ids,uint32_t count,uint32_t *out) {
    if (handle!=playgo_handle || !handle) return PLAYGO_BAD_HANDLE;
    if (!out) return PLAYGO_BAD_POINTER;
    if (ids && !count) return PLAYGO_BAD_SIZE;
    if (!ids) { *out=(uint32_t)playgo_chunks; return 0; }
    uint32_t n=count<(uint32_t)playgo_chunks ? count : (uint32_t)playgo_chunks;
    for (uint32_t i=0;i<n;++i) ids[i]=(uint16_t)i;
    *out=n; return 0;
}
static ABI int32_t playgo_locus(int32_t handle,const uint16_t *ids,uint32_t count,int8_t *loci) {
    if (handle!=playgo_handle || !handle) return PLAYGO_BAD_HANDLE;
    if (!ids || !loci) return PLAYGO_BAD_POINTER;
    if (!count) return PLAYGO_BAD_SIZE;
    for (uint32_t i=0;i<count;++i) {
        if (ids[i]>=playgo_chunks) return PLAYGO_BAD_CHUNK;
        loci[i]=3; /* LocalFast */
    }
    return 0;
}
static ABI int32_t playgo_speed(int32_t handle,int32_t speed) { (void)speed; return handle==playgo_handle && handle ? 0 : PLAYGO_BAD_HANDLE; }
static ABI int32_t playgo_get_speed(int32_t handle,int32_t *speed) {
    if (handle!=playgo_handle || !handle) return PLAYGO_BAD_HANDLE;
    if (!speed) return PLAYGO_BAD_POINTER;
    *speed=2; return 0; /* Full: nothing left to install */
}
/* Progress of installed chunks: done (1 of 1, never a zero total to divide by). */
static ABI int32_t playgo_progress(int32_t handle,const uint16_t *ids,uint32_t count,uint64_t *out) {
    if (handle!=playgo_handle || !handle) return PLAYGO_BAD_HANDLE;
    if (!ids || !out) return PLAYGO_BAD_POINTER;
    if (!count) return PLAYGO_BAD_SIZE;
    for (uint32_t i=0;i<count;++i) if (ids[i]>=playgo_chunks) return PLAYGO_BAD_CHUNK;
    out[0]=out[1]=1; return 0;
}
static ABI int32_t playgo_todo(int32_t handle,const void *list,uint32_t count) {
    if (handle!=playgo_handle || !handle) return PLAYGO_BAD_HANDLE;
    if (!list) return PLAYGO_BAD_POINTER;
    return count ? 0 : PLAYGO_BAD_SIZE; /* everything is installed: nothing to schedule */
}
static ABI int32_t playgo_close(int32_t handle) {
    if (handle!=playgo_handle || !handle) return PLAYGO_BAD_HANDLE;
    playgo_handle=0; return 0;
}
static ABI int32_t playgo_terminate(void) { playgo_handle=0; return 0; }
static ABI int32_t playgo_get_languages(int32_t handle,uint64_t *mask) {
    if (handle!=playgo_handle || !handle) return PLAYGO_BAD_HANDLE;
    if (!mask) return PLAYGO_BAD_POINTER;
    *mask=playgo_languages; return 0;
}
static ABI int32_t playgo_set_languages(int32_t handle,uint64_t mask) {
    if (handle!=playgo_handle || !handle) return PLAYGO_BAD_HANDLE;
    playgo_languages=mask; return 0;
}

/* ---- DiscMap: the game is fully installed, no disc bitmap exists ---- */
#define DISC_MAP_NO_BITMAP ((int32_t)0x81100004)
static ABI int32_t discmap_on_hdd(const char *path,int64_t offset,int64_t size,int32_t *result) {
    (void)path; (void)offset; (void)size; (void)result; return DISC_MAP_NO_BITMAP;
}
static ABI int32_t discmap_8a82(const char *path,int64_t offset,int64_t size,int32_t *flags,int32_t *r1,int32_t *r2) {
    (void)path; (void)offset; (void)size; (void)flags; (void)r1; (void)r2; return DISC_MAP_NO_BITMAP;
}

/* ---- Devices that are absent: mouse, microphone, voice chat ---- */
/* A mouse port opens but never reports a connected device. */
static ABI int32_t mouse_open(int32_t user,int32_t type,int32_t index,const void *param) { (void)user; (void)type; (void)index; (void)param; return new_id(); }
static ABI int32_t mouse_read(int32_t handle,unsigned char *data,int32_t count) {
    (void)handle;
    if (!data || count<1) return (int32_t)0x80DF0001;
    memset(data,0,40); return 1; /* timestamp 0, connected=false */
}
static ABI int32_t mouse_close(int32_t handle) { (void)handle; return 0; }
static ABI int32_t audio_in_open(void) { return AUDIO_IN_NOT_OPENED; }


/* ---- Diablo III (CUSA00242): offline answers for the remaining PSN/network imports ---- */
/* No party service: initialisation succeeds, no party ever exists. */
static ABI int32_t party_ok(void) { return 0; }
/* Common dialogs that need PSN report "not available"; nothing is ever shown. */
#define COMMON_DIALOG_NOT_SUPPORTED ((int32_t)0x80B80004)
static ABI int32_t dialog_unavailable(void) { return COMMON_DIALOG_NOT_SUPPORTED; }
/* sceNetCtlGetResult(eventType, int *errorCode): the last connection attempt failed (no network). */
static ABI int32_t netctl_result(int32_t event,int32_t *error) { (void)event; if (error) *error=(int32_t)0x80412102; return 0; }
/* Voice chat has no ports: attribute queries fail, settings are accepted. */
static ABI int32_t voice_no_port(void) { return (int32_t)0x8082000A; }

/* sceNetGetMemoryPoolStats / sceSslGetMemoryPoolStats(ctx, stats): an empty, unused pool. */
static ABI int32_t pool_stats(int32_t ctx,void *stats) { (void)ctx; if (stats) memset(stats,0,24); return 0; }

static const RuntimeExport exports[]={
    /* Diablo III 1.47 (CUSA00243 update): the account-id ("A") and newer variants */
    {"sceNpPartyRegisterHandlerA",party_ok}, {"sceNpGetParentalControlInfoA",np_signed_out},
    {"sceHttpCreateRequestWithURL2",http_object}, {"sceHttpParseResponseHeader",http_fail},
    {"sceNetGetMemoryPoolStats",pool_stats}, {"sceSslGetMemoryPoolStats",pool_stats},
    {"sceScreenShotSetParam",ok_void}, {"scePthreadCancel",ok_void},
    /* Diablo III offline set */
    {"sceNpPartyInitialize",party_ok}, {"sceNpPartyTerminate",party_ok},
    {"sceNpPartyRegisterHandler",party_ok}, {"sceNpPartyCheckCallback",party_ok},
    {"sceGameCustomDataDialogOpen",dialog_unavailable}, {"sceGameCustomDataDialogGetResult",dialog_unavailable},
    {"sceInvitationDialogOpen",dialog_unavailable}, {"sceInvitationDialogGetResult",dialog_unavailable},
    {"sceHttpCreateConnection",http_object}, {"sceHttpCreateRequest2",http_object},
    {"sceHttpRemoveRequestHeader",ok_void}, {"sceNetResolverAbort",ok_void},
    {"sceNetCtlGetResult",netctl_result},
    {"sceNpGetAccountCountry",np_signed_out}, {"sceNpInGameMessagePrepare",np_signed_out},
    {"sceNpInGameMessageSendData",np_signed_out},
    {"sceNpMatching2GetUserInfoList",np_signed_out}, {"sceNpMatching2SignalingGetConnectionInfo",np_signed_out},
    {"sceNpScoreGetFriendsRanking",np_signed_out}, {"sceNpScoreGetFriendsRankingAsync",np_signed_out},
    {"sceNpScoreGetRankingByNpId",np_signed_out},
    {"sceNpTusGetData",np_signed_out}, {"sceNpTusGetDataVUser",np_signed_out},
    {"sceNpTusGetMultiSlotVariableVUser",np_signed_out}, {"sceNpTusSetData",np_signed_out},
    {"sceNpTusSetDataVUser",np_signed_out},
    {"sceNpLookupCreateRequest",np_request_ctx}, {"sceNpWordFilterCreateTitleCtx",np_request},
    {"sceNpWordFilterCreateAsyncRequest",np_request_ctx}, {"sceNpWordFilterCensorComment",np_signed_out},
    {"sceNpWordFilterPollAsync",np_poll},
    {"sceNpWebApiCreateServicePushEventFilter",np_signed_out}, {"sceNpWebApiDeleteServicePushEventFilter",ok_void},
    {"sceNpWebApiRegisterServicePushEventCallback",np_signed_out},
    {"sceNpWebApiUnregisterServicePushEventCallback",ok_void},
    {"sceSystemServiceShowDisplaySafeAreaSettings",ok_void},
    {"sceVoiceGetPortAttr",voice_no_port}, {"sceVoiceSetMuteFlag",ok_void}, {"sceVoiceSetVolume",ok_void},
    {"sceUserServiceInitialize",user_initialize}, {"sceUserServiceTerminate",user_terminate},
    {"sceUserServiceGetInitialUser",user_initial}, {"sceUserServiceGetLoginUserIdList",user_list},
    {"sceUserServiceGetUserName",user_name}, {"sceUserServiceGetEvent",user_event},
    {"sceSystemServiceParamGetInt",system_param}, {"sceSystemServiceGetStatus",system_status},
    {"sceSystemServiceReceiveEvent",system_event}, {"sceSystemServiceHideSplashScreen",hide_splash},
    {"sceSystemServiceLaunchWebBrowser",launch_browser},
    {"sceSystemServiceGetDisplaySafeAreaInfo",safe_area}, {"sceSystemServiceDisableMusicPlayer",disable_music_player},
    {"sceNetInit",net_init}, {"sceNetTerm",net_term}, {"sceNetErrnoLoc",net_errno_loc},
    {"sceNetPoolCreate",net_pool_create}, {"sceNetPoolDestroy",net_pool_destroy},
    {"sceNetEpollCreate",net_epoll_create}, {"sceNetEpollDestroy",net_epoll_destroy},
    {"sceNetResolverCreate",net_resolver_create}, {"sceNetResolverDestroy",net_resolver_destroy},
    {"sceNetHtons",net_htons}, {"sceNetNtohs",net_ntohs}, {"sceNetHtonl",net_htonl}, {"sceNetNtohl",net_ntohl},
    {"sceNetInetPton",net_pton}, {"sceNetInetNtop",net_ntop},
    {"sceNetSocket",net_unreachable}, {"sceNetConnect",net_unreachable}, {"sceNetBind",net_unreachable},
    {"sceNetListen",net_unreachable}, {"sceNetAccept",net_unreachable}, {"sceNetSend",net_unreachable},
    {"sceNetSendto",net_unreachable}, {"sceNetRecv",net_unreachable}, {"sceNetRecvfrom",net_unreachable},
    {"sceNetSetsockopt",net_unreachable}, {"sceNetGetsockopt",net_unreachable},
    {"sceNetGetsockname",net_unreachable}, {"sceNetShutdown",net_unreachable},
    {"sceNetSocketClose",net_unreachable}, {"sceNetSocketAbort",net_unreachable},
    {"sceNetEpollControl",net_unreachable}, {"sceNetEpollWait",net_unreachable}, {"sceNetEpollAbort",net_unreachable},
    {"sceNetResolverStartNtoa",net_unreachable}, {"sceNetResolverStartAton",net_unreachable},
    {"sceNetCtlGetState",netctl_state}, {"sceNetCtlGetInfo",netctl_info},
    {"sceNetCtlRegisterCallback",netctl_register}, {"sceNetCtlCheckCallback",netctl_check},
    {"sceNetCtlUnregisterCallback",netctl_unregister}, {"sceNetCtlGetNatInfo",netctl_nat},
    {"sceSslInit",lib_init_id}, {"sceSslTerm",ok_void},
    {"sceHttpInit",lib_init_id}, {"sceHttpTerm",ok_void},
    {"sceHttpCreateTemplate",http_object}, {"sceHttpDeleteTemplate",ok_void},
    {"sceHttpCreateConnectionWithURL",http_object}, {"sceHttpCreateRequestWithURL",http_object},
    {"sceHttpSendRequest",http_fail}, {"sceHttpCreateEpoll",http_epoll},
    {"sceHttpSetNonblock",ok_void}, {"sceHttpSetConnectTimeOut",ok_void},
    {"sceHttpsEnableOption",ok_void}, {"sceHttpsDisableOption",ok_void},
    {"sceHttpAddRequestHeader",ok_void}, {"sceHttpSetRequestContentLength",ok_void},
    {"sceHttpDeleteConnection",ok_void}, {"sceHttpDeleteRequest",ok_void},
    {"sceHttpAbortWaitRequest",ok_void}, {"sceHttpDestroyEpoll",ok_void},
    {"sceHttpSetEpoll",ok_void}, {"sceHttpUnsetEpoll",ok_void}, {"sceHttpWaitRequest",http_wait},
    {"sceHttpGetStatusCode",http_fail}, {"sceHttpGetResponseContentLength",http_fail},
    {"sceHttpReadData",http_fail},
    {"sceNpGetState",np_state}, {"sceNpGetOnlineId",np_signed_out}, {"sceNpGetNpId",np_signed_out},
    {"sceNpRegisterStateCallback",np_register}, {"sceNpUnregisterStateCallback",ok_void},
    {"sceNpRegisterGamePresenceCallback",np_register_void}, {"sceNpRegisterPlusEventCallback",np_register},
    {"sceNpUnregisterPlusEventCallback",ok_void}, {"sceNpCheckCallback",ok_void},
    {"sceNpSetNpTitleId",ok_void}, {"sceNpNotifyPlusFeature",ok_void}, {"sceNpSetContentRestriction",ok_void},
    {"sceNpCreateAsyncRequest",np_request}, {"sceNpDeleteRequest",ok_void}, {"sceNpAbortRequest",ok_void},
    {"sceNpPollAsync",np_poll}, {"sceNpCheckNpAvailability",np_signed_out},
    {"sceNpGetParentalControlInfo",np_signed_out}, {"sceNpCheckPlus",np_signed_out},
    {"sceNpGetGamePresenceStatus",np_signed_out},
    {"sceNpCmpNpId",np_compare}, {"sceNpCmpOnlineId",np_compare},
    {"sceNpAuthCreateAsyncRequest",np_request}, {"sceNpAuthDeleteRequest",ok_void},
    {"sceNpAuthPollAsync",np_poll}, {"sceNpAuthGetAuthorizationCode",np_signed_out},
    {"sceNpLookupCreateTitleCtx",np_request}, {"sceNpLookupDeleteTitleCtx",ok_void},
    {"sceNpLookupCreateAsyncRequest",np_request_ctx}, {"sceNpLookupDeleteRequest",ok_void},
    {"sceNpLookupAbortRequest",ok_void}, {"sceNpLookupPollAsync",np_poll}, {"sceNpLookupNpId",np_signed_out},
    {"sceNpScoreCreateNpTitleCtx",np_request_ctx}, {"sceNpScoreDeleteNpTitleCtx",ok_void},
    {"sceNpScoreCreateRequest",np_request}, {"sceNpScoreDeleteRequest",ok_void}, {"sceNpScoreAbortRequest",ok_void},
    {"sceNpWebApiInitialize",lib_init_id}, {"sceNpWebApiTerminate",ok_void},
    {"sceNpWebApiCreateContext",np_signed_out},
    {"sceNpWebApiCreateRequest",np_signed_out}, {"sceNpWebApiSendRequest",np_signed_out},
    {"sceNpWebApiDeleteRequest",ok_void}, {"sceNpWebApiAbortRequest",ok_void},
    {"sceNpWebApiDeleteContext",ok_void}, {"sceNpWebApiReadData",np_signed_out},
    {"sceNpWebApiGetHttpStatusCode",np_signed_out}, {"sceNpWebApiGetHttpResponseHeaderValue",np_signed_out},
    {"sceNpWebApiGetHttpResponseHeaderValueLength",np_signed_out},
    {"sceNpWebApiCreatePushEventFilter",np_signed_out}, {"sceNpWebApiDeletePushEventFilter",ok_void},
    {"sceNpWebApiRegisterPushEventCallback",np_signed_out}, {"sceNpWebApiUnregisterPushEventCallback",ok_void},
    {"sceNpWebApiUtilityParseNpId",np_signed_out},
    {"sceNpMatching2ContextStart",np_signed_out}, {"sceNpMatching2ContextStop",ok_void},
    {"sceNpMatching2DestroyContext",ok_void},
    {"sceNpMatching2RegisterContextCallback",ok_void}, {"sceNpMatching2RegisterLobbyEventCallback",ok_void},
    {"sceNpMatching2RegisterRoomEventCallback",ok_void}, {"sceNpMatching2RegisterSignalingCallback",ok_void},
    {"sceNpMatching2SetDefaultRequestOptParam",ok_void},
    {"sceNpMatching2CreateJoinRoom",np_signed_out}, {"sceNpMatching2JoinRoom",np_signed_out},
    {"sceNpMatching2LeaveRoom",np_signed_out}, {"sceNpMatching2SearchRoom",np_signed_out},
    {"sceNpMatching2GetServerId",np_signed_out}, {"sceNpMatching2GetWorldInfoList",np_signed_out},
    {"sceNpMatching2GetLobbyInfoList",np_signed_out}, {"sceNpMatching2JoinLobby",np_signed_out},
    {"sceNpMatching2LeaveLobby",np_signed_out}, {"sceNpMatching2GrantRoomOwner",np_signed_out},
    {"sceNpMatching2KickoutRoomMember",np_signed_out}, {"sceNpMatching2SetRoomDataExternal",np_signed_out},
    {"sceNpMatching2SetRoomDataInternal",np_signed_out}, {"sceNpMatching2SetRoomMemberDataInternal",np_signed_out},
    {"sceNpMatching2SignalingGetConnectionStatus",np_signed_out}, {"sceNpMatching2SignalingGetPingInfo",np_signed_out},
    {"sceNpSignalingDeleteContext",ok_void}, {"sceNpSignalingActivateConnection",np_signed_out},
    {"sceNpSignalingDeactivateConnection",ok_void}, {"sceNpSignalingGetConnectionStatus",np_signed_out},
    {"sceNpScoreCensorComment",np_signed_out}, {"sceNpScoreSanitizeComment",np_signed_out},
    {"sceNpScoreGetBoardInfo",np_signed_out}, {"sceNpScoreGetGameData",np_signed_out},
    {"sceNpScoreGetRankingByNpIdPcId",np_signed_out}, {"sceNpScoreGetRankingByRange",np_signed_out},
    {"sceNpScoreRecordGameData",np_signed_out}, {"sceNpScoreRecordScore",np_signed_out},
    {"sceNpScoreSetPlayerCharacterId",ok_void},
    {"sceVoiceCreatePort",voice_port}, {"sceVoiceDeletePort",ok_void},
    {"sceVoiceConnectIPortToOPort",ok_void}, {"sceVoiceDisconnectIPortFromOPort",ok_void},
    {"sceVoiceStart",ok_void}, {"sceVoiceStop",ok_void}, {"sceVoiceGetPortInfo",voice_info},
    {"sceVoiceReadFromOPort",voice_read}, {"sceVoiceWriteToIPort",voice_write},
    {"sceAudioInInput",audio_in_open}, {"sceAudioInClose",audio_in_open},
    {"sceNpMatching2Initialize",ok_void}, {"sceNpMatching2Terminate",ok_void},
    {"sceNpMatching2CreateContext",np_signed_out},
    /* WipEout (NpToolkit2): the toolkit's callback hooks and the account-id ("A") variants
     * answer like the calls above: offline, signed out. */
    {"sceNetCtlRegisterCallbackForNpToolkit",netctl_register}, {"sceNetCtlUnregisterCallbackForNpToolkit",netctl_unregister},
    {"sceNetCtlCheckCallbackForNpToolkit",netctl_check},
    {"sceNpRegisterStateCallbackForToolkit",ok_void}, {"sceNpUnregisterStateCallbackForToolkit",ok_void},
    {"sceNpCheckCallbackForLib",ok_void},
    {"sceUserServiceRegisterEventCallback",user_register_callback},
    {"sceUserServiceUnregisterEventCallback",user_unregister_callback},
    {"sceNpGetAccountIdA",np_signed_out}, {"sceNpGetAccountCountryA",np_signed_out},
    {"sceNpGetAccountLanguageA",np_signed_out}, {"sceNpGetAccountDateOfBirthA",np_signed_out},
    {"sceNpGetUserIdByAccountId",np_signed_out}, {"sceNpCheckNpAvailabilityA",np_signed_out},
    {"sceNpCheckNpReachability",np_signed_out}, {"sceNpGetNpReachabilityState",np_signed_out},
    {"sceNpCreateRequest",np_request},
    {"sceNpInGameMessageInitialize",lib_init_id}, {"sceNpInGameMessageTerminate",ok_void},
    {"sceNpInGameMessageCreateHandle",np_request}, {"sceNpInGameMessageDeleteHandle",ok_void},
    {"sceNpInGameMessagePrepareA",np_signed_out}, {"sceNpInGameMessageSendDataA",np_signed_out},
    {"sceNpInGameMessageGetMemoryPoolStatistics",np_signed_out},
    {"sceNpAuthCreateRequest",np_request}, {"sceNpAuthAbortRequest",ok_void},
    {"sceNpAuthGetAuthorizationCodeA",np_signed_out}, {"sceNpAuthGetIdTokenA",np_signed_out},
    {"sceNpScoreCreateNpTitleCtxA",np_request_ctx},
    {"sceNpScoreGetFriendsRankingA",np_signed_out}, {"sceNpScoreGetFriendsRankingForCrossSave",np_signed_out},
    {"sceNpScoreGetGameDataByAccountId",np_signed_out}, {"sceNpScoreGetRankingByAccountId",np_signed_out},
    {"sceNpScoreGetRankingByAccountIdForCrossSave",np_signed_out}, {"sceNpScoreGetRankingByAccountIdPcId",np_signed_out},
    {"sceNpScoreGetRankingByAccountIdPcIdForCrossSave",np_signed_out}, {"sceNpScoreGetRankingByRangeA",np_signed_out},
    {"sceNpScoreGetRankingByRangeForCrossSave",np_signed_out},
    {"sceNpTusCreateNpTitleCtxA",np_request_ctx}, {"sceNpTssCreateNpTitleCtxA",np_request_ctx},
    {"sceNpTusDeleteNpTitleCtx",ok_void}, {"sceNpTusCreateRequest",np_request},
    {"sceNpTusDeleteRequest",ok_void}, {"sceNpTusAbortRequest",ok_void},
    {"sceNpTssGetData",np_signed_out}, {"sceNpTusGetDataA",np_signed_out}, {"sceNpTusGetDataAVUser",np_signed_out},
    {"sceNpTusGetDataForCrossSave",np_signed_out}, {"sceNpTusGetDataForCrossSaveVUser",np_signed_out},
    {"sceNpTusSetDataA",np_signed_out}, {"sceNpTusSetDataAVUser",np_signed_out},
    {"sceNpTusAddAndGetVariableA",np_signed_out}, {"sceNpTusAddAndGetVariableAVUser",np_signed_out},
    {"sceNpTusAddAndGetVariableForCrossSave",np_signed_out}, {"sceNpTusAddAndGetVariableForCrossSaveVUser",np_signed_out},
    {"sceNpTusGetMultiSlotVariableA",np_signed_out}, {"sceNpTusGetMultiSlotVariableAVUser",np_signed_out},
    {"sceNpTusGetMultiSlotVariableForCrossSave",np_signed_out}, {"sceNpTusGetMultiSlotVariableForCrossSaveVUser",np_signed_out},
    {"sceNpTusSetMultiSlotVariableA",np_signed_out}, {"sceNpTusSetMultiSlotVariableVUser",np_signed_out},
    {"sceNpTusDeleteMultiSlotDataA",np_signed_out}, {"sceNpTusDeleteMultiSlotDataVUser",np_signed_out},
    {"sceNpMatching2CreateContextA",np_signed_out}, {"sceNpMatching2CreateJoinRoomA",np_signed_out},
    {"sceNpMatching2JoinRoomA",np_signed_out}, {"sceNpMatching2GetUserInfoListA",np_signed_out},
    {"sceNpMatching2GetRoomDataExternalList",np_signed_out}, {"sceNpMatching2GetRoomDataInternal",np_signed_out},
    {"sceNpMatching2GetRoomMemberDataInternal",np_signed_out}, {"sceNpMatching2GetRoomMemberIdListLocal",np_signed_out},
    {"sceNpMatching2GetSignalingOptParamLocal",np_signed_out}, {"sceNpMatching2SetSignalingOptParam",np_signed_out},
    {"sceNpMatching2SetUserInfo",np_signed_out}, {"sceNpMatching2SignalingGetConnectionInfoA",np_signed_out},
    {"sceNpMatching2SendRoomChatMessage",np_signed_out}, {"sceNpMatching2SendRoomMessage",np_signed_out},
    {"sceNpMatching2RegisterRoomMessageCallback",ok_void},
    {"sceNpMatching2GetMemoryInfo",np_signed_out}, {"sceNpMatching2GetSslMemoryInfo",np_signed_out},
    {"sceNpWebApiCreateContextA",np_signed_out}, {"sceNpWebApiCreateHandle",np_request},
    {"sceNpWebApiDeleteHandle",ok_void}, {"sceNpWebApiSendRequest2",np_signed_out},
    {"sceNpWebApiCreateExtdPushEventFilter",np_signed_out}, {"sceNpWebApiDeleteExtdPushEventFilter",ok_void},
    {"sceNpWebApiRegisterExtdPushEventCallbackA",np_signed_out}, {"sceNpWebApiUnregisterExtdPushEventCallback",ok_void},
    {"sceNpWebApiGetMemoryPoolStats",np_signed_out},
    {"sceNpWordFilterCreateTitleCtxA",np_request_ctx}, {"sceNpWordFilterDeleteTitleCtx",ok_void},
    {"sceNpWordFilterCreateRequest",np_request}, {"sceNpWordFilterDeleteRequest",ok_void},
    {"sceNpWordFilterAbortRequest",ok_void}, {"sceNpWordFilterSanitizeComment",np_signed_out},
    {"sceNpBandwidthTestInitStart",np_signed_out}, {"sceNpBandwidthTestGetStatus",np_signed_out},
    {"sceNpBandwidthTestAbort",ok_void}, {"sceNpBandwidthTestShutdown",np_signed_out},
    {"sceNpSnsFacebookCreateRequest",np_request}, {"sceNpSnsFacebookDeleteRequest",ok_void},
    {"sceNpSnsFacebookGetAccessToken",np_signed_out},
    {"sceNpSignalingInitialize",ok_void}, {"sceNpSignalingTerminate",ok_void},
    {"sceNpSignalingCreateContext",np_signed_out},
    {"sceCommonDialogInitialize",common_init},
    {"sceMsgDialogInitialize",msg_init}, {"sceMsgDialogOpen",msg_open},
    {"sceMsgDialogUpdateStatus",msg_status}, {"sceMsgDialogTerminate",msg_term},
    {"sceMsgDialogClose",msg_close}, {"sceMsgDialogProgressBarSetValue",msg_progress},
    {"sceMsgDialogGetResult",msg_result}, {"sceMsgDialogGetStatus",msg_status},
    {"sceSaveDataDialogInitialize",save_init}, {"sceSaveDataDialogOpen",save_open},
    {"sceSaveDataDialogUpdateStatus",save_status}, {"sceSaveDataDialogTerminate",save_term},
    {"sceSaveDataDialogGetStatus",save_status}, {"sceSaveDataDialogClose",save_close},
    {"sceSaveDataDialogProgressBarSetValue",save_progress}, {"sceSaveDataDialogGetResult",save_result},
    {"sceSaveDataDialogIsReadyToDisplay",save_ready},
    {"sceNpProfileDialogInitialize",profile_init}, {"sceNpProfileDialogOpen",profile_open},
    {"sceNpProfileDialogUpdateStatus",profile_status}, {"sceNpProfileDialogTerminate",profile_term},
    {"sceNpProfileDialogGetResult",profile_result},
    {"sceNpCommerceDialogInitialize",commerce_init}, {"sceNpCommerceDialogOpen",commerce_open},
    {"sceNpCommerceDialogUpdateStatus",commerce_status}, {"sceNpCommerceDialogTerminate",commerce_term},
    {"sceSigninDialogInitialize",signin_init}, {"sceSigninDialogOpen",signin_open},
    {"sceSigninDialogUpdateStatus",signin_update_status}, {"sceSigninDialogGetStatus",signin_get_status},
    {"sceSigninDialogGetResult",signin_result}, {"sceSigninDialogClose",signin_close},
    {"sceSigninDialogTerminate",signin_term},
    {"sceImeDialogInit",ime_init}, {"sceImeDialogGetStatus",ime_status}, {"sceImeDialogGetResult",ime_result},
    {"sceImeDialogTerm",ime_term}, {"sceImeDialogAbort",ime_term},
    {"sceNpTrophyCreateContext",trophy_context}, {"sceNpTrophyCreateHandle",trophy_handle},
    {"sceNpTrophyRegisterContext",trophy_register}, {"sceNpTrophyUnlockTrophy",trophy_unlock},
    {"sceNpTrophyGetGameInfo",trophy_game_info}, {"sceNpTrophyGetTrophyInfo",trophy_info},
    {"sceNpTrophyGetTrophyUnlockState",trophy_unlock_state}, {"sceNpTrophyAbortHandle",trophy_release},
    {"sceNpTrophyDestroyHandle",trophy_release}, {"sceNpTrophyDestroyContext",trophy_release},
    {"scePlayGoInitialize",playgo_init}, {"scePlayGoOpen",playgo_open}, {"scePlayGoGetChunkId",playgo_chunk_ids},
    {"scePlayGoGetLocus",playgo_locus}, {"scePlayGoSetInstallSpeed",playgo_speed},
    {"scePlayGoGetInstallSpeed",playgo_get_speed}, {"scePlayGoGetProgress",playgo_progress},
    {"scePlayGoSetToDoList",playgo_todo}, {"scePlayGoClose",playgo_close}, {"scePlayGoTerminate",playgo_terminate},
    {"scePlayGoGetLanguageMask",playgo_get_languages}, {"scePlayGoSetLanguageMask",playgo_set_languages},
    {"sceMouseInit",ok_void}, {"sceMouseOpen",mouse_open}, {"sceMouseRead",mouse_read}, {"sceMouseClose",mouse_close},
    {"sceAudioInOpen",audio_in_open},
    {"sceDiscMapIsRequestOnHDD",discmap_on_hdd}, {"sceDiscMap_8A828CAEE7EDD5E9",discmap_8a82},
    {"sceVoiceInit",ok_void}, {"sceVoiceEnd",ok_void},
    /* Knack: the pre-account-id (SDK 1.x) NP score, TUS and auth calls, offline as above. */
    {"sceNetCtlInit",ok_void}, {"sceHttpCreateRequest",http_object},
    {"sceNpAuthSetTimeout",ok_void}, {"sceNpAuthWaitAsync",np_poll},
    {"sceNpScoreRecordScoreAsync",np_signed_out}, {"sceNpScoreGetRankingByNpIdAsync",np_signed_out},
    {"sceNpScoreGetRankingByRangeAsync",np_signed_out}, {"sceNpScorePollAsync",np_poll},
    {"sceNpTusCreateNpTitleCtx",np_request_ctx}, {"sceNpTusGetMultiUserVariable",np_signed_out},
    {"sceNpTusGetMultiSlotVariable",np_signed_out}, {"sceNpTusSetMultiSlotVariable",np_signed_out},
};
uintptr_t runtime_services_resolve(const char *name) { return RUNTIME_LOOKUP(exports,name); }
