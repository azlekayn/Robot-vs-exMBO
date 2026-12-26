/* System services contracts: dialogs (progress bars run until closed), PlayGo, trophies. */
#undef NDEBUG /* the checks are asserts; release builds define NDEBUG */
#include "../src/runtime_services.c"
#include <assert.h>

uintptr_t runtime_lookup(const RuntimeExport *table, size_t count, const char *nid) { (void)table; (void)count; (void)nid; return 0; }
int exmbogpu_text_input_begin(const char *text, const char *prompt) { (void)text; (void)prompt; return 0; }
int exmbogpu_text_input_poll(char *text, uint64_t size) { (void)text; (void)size; return 0; }
/* trophy00.trp with 3 entries: a config and two trophy icons. */
static unsigned char trp[0x60+3*64];
static char test_dir[256];
int64_t runtime_file_open(const char *path, int flags, int mode) { (void)flags; (void)mode; return strstr(path,"trophy00.trp") ? 7 : -1; }
int64_t runtime_file_read(int fd, void *buffer, uint64_t size) { if (fd!=7) return -1; size=size<sizeof(trp) ? size : sizeof(trp); memcpy(buffer,trp,size); return (int64_t)size; }
const char *runtime_file_user_dir(void) { return test_dir; }
static int notices;
static char last_notice[256];
void exmbogpu_notice(const char *text) { snprintf(last_notice,sizeof last_notice,"%s",text); ++notices; }
int64_t runtime_file_close(int fd) { (void)fd; return 0; }
static int choice_next=-1;
int exmbogpu_choice_begin(const char *title, const char *const *items, const char *const *images, int count, int focus, int wait_release) { (void)title; (void)items; (void)images; (void)focus; (void)wait_release; return count>0; }
int exmbogpu_choice_poll(void) { return choice_next; }
int runtime_savedata_param(int32_t user, const char *dir, void *param) { (void)user; (void)dir; (void)param; return -1; }
int runtime_savedata_icon(int32_t user, const char *dir, char *out, size_t size) { (void)user; (void)dir; (void)out; (void)size; return -1; }
static unsigned pad_users; /* bit N: user N's gamepad is connected */
unsigned runtime_pad_users(void) { return pad_users; }
/* The online module's presence (src/runtime_net_online.c): true when the module is loaded and
 * initialized. It is NOT the sign-in state; the separate query answers that. */
static int online_active;
int runtime_net_online_active(void) { return online_active; }
static int online_authenticated, online_auth_queries;
static int32_t online_auth_user;
int runtime_net_online_user_authenticated(int32_t user_id) {
    ++online_auth_queries; online_auth_user=user_id;
    return online_active && online_authenticated;
}
/* Profiles (runtime_profiles.c, tested in test_profiles.c): each seat's name, and the calls. */
static char profile_names[5][RUNTIME_PROFILE_NAME_SIZE]={"","Player","Player 2","Player 3","Player 4"};
static int prompt_calls, yields;
void runtime_profile_name(int user, char out[RUNTIME_PROFILE_NAME_SIZE]) { snprintf(out,RUNTIME_PROFILE_NAME_SIZE,"%s",profile_names[user]); }
void runtime_profile_prompts(void) { ++prompt_calls; }
void runtime_profile_yield(void) { ++yields; }
static unsigned addons_ready;
unsigned runtime_content_addons_ready(void) { return addons_ready; }
static struct { int count; int32_t event[2]; } heard;
static ABI void heard_event(const int32_t *event, void *arg) {
    assert(arg==&heard);
    ++heard.count; heard.event[0]=event[0]; heard.event[1]=event[1];
}

int main(void) {
    unsigned char param[128]={0}, result[64]={0}; /* the game zeroes the pointers it does not want */
    uint32_t value;

    /* MsgDialog: a user message finishes with OK; a progress bar runs until closed. */
    assert(msg_init()==0);
    memset(param+56,0,4); param[56]=1;
    assert(msg_open(param)==0 && msg_status()==DIALOG_FINISHED);
    assert(msg_result(result)==0);
    memcpy(&value,result+4,4); assert(value==1);
    param[56]=2;
    assert(msg_open(param)==0 && msg_status()==DIALOG_RUNNING);
    assert(msg_result(result)==DIALOG_NOT_FINISHED);
    assert(msg_progress(0,50)==0 && msg_progress(1,50)==DIALOG_PARAM_INVALID);
    assert(msg_close()==0 && msg_status()==DIALOG_FINISHED && msg_close()==DIALOG_NOT_RUNNING);
    assert(msg_progress(0,100)==DIALOG_NOT_RUNNING);
    assert(msg_result(NULL)==DIALOG_ARG_NULL);
    assert(msg_term()==0 && msg_open(NULL)==DIALOG_ARG_NULL);

    /* SaveDataDialog: mode at offset 52 (5 = progress bar); result after the mode field. */
    assert(save_init()==0 && save_ready()==1);
    param[52]=5;
    assert(save_open(param)==0 && save_status()==DIALOG_RUNNING && save_progress(0,10)==0);
    assert(save_close()==0 && save_result(result)==0);
    memcpy(&value,result+8,4); assert(value==0); /* closed by the game: no button */
    param[52]=2;
    assert(save_open(param)==0 && save_status()==DIALOG_FINISHED && save_result(result)==0);
    memcpy(&value,result+8,4); assert(value==1);
    assert(save_term()==0);

    /* Save list: the player's choice comes back as the save directory. */
    char names[2][32]={"SAVE0001","SAVE0002"}, chosen[32];
    unsigned char items[64]={0}, list[128]={0}, out[64]={0};
    const char *names_ptr=names[0]; uint32_t name_count=2; const char *new_title="New";
    memcpy(items+16,&names_ptr,8); memcpy(items+24,&name_count,4); memcpy(items+32,&new_title,8);
    unsigned char *items_ptr=items; char *chosen_ptr=chosen;
    list[52]=1; list[56]=2; memcpy(list+72,&items_ptr,8);
    memcpy(out+16,&chosen_ptr,8);
    assert(save_init()==0 && save_open(list)==0 && save_status()==DIALOG_RUNNING);
    /* The save list takes the overlay from a joining player's profile list, which waits. */
    assert(yields>0 && runtime_dialog_busy());
    choice_next=2; /* entries: New save, SAVE0001, SAVE0002 */
    assert(save_status()==DIALOG_FINISHED && save_result(out)==0 && !strcmp(chosen,"SAVE0002"));
    memcpy(&value,out+4,4); assert(value==0);
    memcpy(&value,out+8,4); assert(value==1);
    assert(save_open(list)==0);
    choice_next=0;
    assert(save_status()==DIALOG_FINISHED && save_result(out)==0 && chosen[0]==0); /* new save */
    assert(save_open(list)==0);
    choice_next=-2;
    assert(save_status()==DIALOG_FINISHED && save_result(out)==0);
    memcpy(&value,out+4,4); assert(value==SAVE_RESULT_CANCELED);
    assert(save_term()==0);

    /* PlayGo: installed, full speed, progress never divides by zero. */
    int32_t handle=0; uint64_t progress[2]; int32_t speed; uint16_t chunk=0;
    assert(playgo_init(NULL)==0 && playgo_open(&handle,NULL)==0);
    assert(playgo_get_speed(handle,&speed)==0 && speed==2);
    assert(playgo_progress(handle,&chunk,1,progress)==0 && progress[0]==progress[1] && progress[1]);
    assert(playgo_progress(handle,&chunk,0,progress)==PLAYGO_BAD_SIZE);
    assert(playgo_todo(handle,&chunk,1)==0 && playgo_todo(handle,NULL,1)==PLAYGO_BAD_POINTER);
    assert(playgo_close(handle)==0 && playgo_close(handle)==PLAYGO_BAD_HANDLE && playgo_terminate()==0);

    /* Trophies: none at first; an unlock is shown once and kept in the test output tree. */
    const char *test_out = getenv("EXMBO_TEST_OUT");
    if (!test_out || !*test_out) test_out = "out";
    snprintf(test_dir, sizeof test_dir, "%s", test_out);
    char trophy_path[512], tsv_path[512];
    snprintf(trophy_path, sizeof trophy_path, "%s/trophies.txt", test_out);
    snprintf(tsv_path, sizeof tsv_path, "%s/trophies.tsv", test_out);
    remove(trophy_path);
    trp[0x13]=3; strcpy((char *)trp+0x60,"TROPCONF.ESFM"); strcpy((char *)trp+0xa0,"TROP000.PNG"); strcpy((char *)trp+0xe0,"TROP001.PNG");
    uint32_t flags[4]={~0u,~0u,~0u,~0u}, count=7;
    assert(trophy_unlock_state(1,1,flags,&count)==0 && !flags[0] && !flags[3] && count==2);
    int32_t platinum=0;
    assert(trophy_unlock(1,1,33,&platinum)==0 && platinum==-1 && notices==1);
    assert(trophy_unlock(1,1,33,&platinum)==TROPHY_ALREADY_UNLOCKED && notices==1);
    assert(trophy_unlock(1,1,128,&platinum)==TROPHY_INVALID_ID);
    trophies_loaded=0; trophy_count=0; memset(trophy_flags,0,sizeof(trophy_flags)); /* a new start */
    assert(trophy_unlock_state(1,1,flags,&count)==0 && flags[1]==2u && !flags[0] && count==2);
    assert(trophy_unlock_state(1,1,NULL,&count)==TROPHY_INVALID && trophy_release(0)==TROPHY_INVALID);
    assert(!strcmp(last_notice,"Trophy unlocked (33)")); /* no list: the number */
    { /* "id unix-time" per line; an older file (ids alone) still loads. */
      FILE *f=fopen(trophy_path,"r"); int id=0; long long when=0;
      assert(f && fscanf(f,"%d %lld",&id,&when)==2 && id==33 && when>1700000000LL); fclose(f);
      f=fopen(trophy_path,"w"); fputs("5\n40 1790000000\n",f); fclose(f);
      trophies_loaded=0; trophy_count=0; memset(trophy_flags,0,sizeof(trophy_flags));
      assert(trophy_unlock_state(1,1,flags,&count)==0 && flags[0]==1u<<5 && flags[1]==1u<<8); }

    /* With the port's list: the name in the notice, and the platinum once its group is complete
     * (trophy 3 is an add-on's, another group, and does not count). */
    remove(trophy_path);
    FILE *tsv=fopen(tsv_path,"w");
    fputs("0\tplatinum\t0\tThe Platinum\n1\tbronze\t0\tDeep Pockets\n2\tsilver\t0\tBatting 500\n"
          "3\tbronze\t1\tBone Skewer\nbad line\n",tsv);
    fclose(tsv);
    setenv("EXMBO_TROPHY_LIST",tsv_path,1);
    trophies_loaded=0; trophy_count=0; memset(trophy_flags,0,sizeof(trophy_flags)); memset(trophy_list,0,sizeof(trophy_list));
    notices=0;
    assert(trophy_unlock(1,1,1,&platinum)==0 && platinum==-1 && notices==1);
    assert(!strcmp(last_notice,"Trophy unlocked · Bronze\nDeep Pockets"));
    assert(trophy_unlock(1,1,3,&platinum)==0 && platinum==-1 && notices==2);
    assert(trophy_unlock(1,1,2,&platinum)==0 && platinum==0 && notices==4);
    assert(!strcmp(last_notice,"Trophy unlocked · Platinum\nThe Platinum"));
    assert(trophy_unlock(1,1,0,&platinum)==TROPHY_ALREADY_UNLOCKED);
    setenv("EXMBO_LANGUAGE","17",1);
    trophies_loaded=0; memset(trophy_flags,0,sizeof(trophy_flags)); remove(trophy_path);
    assert(trophy_unlock(1,1,2,&platinum)==0 && platinum==-1);
    assert(!strcmp(last_notice,"Troféu desbloqueado · Prata\nBatting 500"));
    unsetenv("EXMBO_LANGUAGE"); unsetenv("EXMBO_TROPHY_LIST");
    trophies_loaded=0; memset(trophy_flags,0,sizeof(trophy_flags)); remove(trophy_path); remove(tsv_path);

    /* Users: 1 logs in at start; 2..4 log in and out with their own gamepads (local co-op). */
    int32_t event[2], ids[4];
    char name[17];
    assert(user_event(event)==0 && event[0]==0 && event[1]==USER_ID);
    assert(user_event(event)==USER_NO_EVENT);
    assert(user_list(ids)==0 && ids[0]==USER_ID && ids[1]==-1 && ids[2]==-1 && ids[3]==-1);
    pad_users=1u<<2;
    assert(user_event(event)==0 && event[0]==0 && event[1]==2);
    assert(user_event(event)==USER_NO_EVENT);
    assert(user_list(ids)==0 && ids[1]==2 && ids[2]==-1);
    assert(user_name(2,name,sizeof name)==0 && !strcmp(name,"Player 2"));
    /* #23, #86: each user is named as the profile in its seat. */
    snprintf(profile_names[1],sizeof profile_names[1],"Ação Bárbaro");
    snprintf(profile_names[2],sizeof profile_names[2],"Leah");
    assert(user_name(USER_ID,name,sizeof name)==0 && !strcmp(name,"Ação Bárbaro"));
    assert(user_name(2,name,sizeof name)==0 && !strcmp(name,"Leah"));
    assert(user_name(2,name,4)==(int32_t)0x8096000a);
    pad_users|=(1u<<3)|(1u<<4); /* two more at once: one event each, lowest first */
    assert(user_event(event)==0 && event[0]==0 && event[1]==3);
    assert(user_event(event)==0 && event[0]==0 && event[1]==4);
    assert(user_event(event)==USER_NO_EVENT);
    assert(user_list(ids)==0 && ids[1]==2 && ids[2]==3 && ids[3]==4);
    assert(user_name(4,name,sizeof name)==0 && !strcmp(name,"Player 4"));
    assert(user_name(5,name,sizeof name)==USER_INVALID_ARGUMENT);
    pad_users=(1u<<2)|(1u<<4);
    assert(user_event(event)==0 && event[0]==1 && event[1]==3);
    pad_users=0;
    assert(user_event(event)==0 && event[0]==1 && event[1]==2);
    assert(user_event(event)==0 && event[0]==1 && event[1]==4);
    assert(user_event(event)==USER_NO_EVENT);
    /* The callback hears the same, from player 1's pad reads (every 30th). */
    assert(user_register_callback(heard_event,&heard)==0);
    pad_users=1u<<2;
    prompt_calls=0;
    for (int i=0;i<30;++i) runtime_user_events();
    assert(prompt_calls==30); /* a joining player's profile list follows every read */
    assert(heard.count==1 && heard.event[0]==0 && heard.event[1]==2);
    for (int i=0;i<60;++i) runtime_user_events();
    assert(heard.count==1);
    pad_users=0;
    for (int i=0;i<30;++i) runtime_user_events();
    assert(heard.count==2 && heard.event[0]==1);
    assert(user_unregister_callback()==0);

    /* One entitlement update event once add-ons can be listed (Diablo III 1.47), then none. */
    unsigned char status[12]; int32_t sys_event[64]; int32_t pending;
    assert(system_status(status)==0 && (memcpy(&pending,status,4),pending)==0);
    assert(system_event(sys_event)==SYSTEM_NO_EVENT);
    addons_ready=2;
    assert(system_status(status)==0 && (memcpy(&pending,status,4),pending)==1);
    assert(system_event(sys_event)==0 && sys_event[0]==0x10000003);
    assert(system_status(status)==0 && (memcpy(&pending,status,4),pending)==0);
    assert(system_event(sys_event)==SYSTEM_NO_EVENT && system_event(NULL)==SYSTEM_PARAMETER);

    float ratio=0; assert(safe_area(&ratio)==0 && ratio==1.0f && safe_area(NULL)==SYSTEM_PARAMETER);

    /* The console's enter button (parameter 1000): 1 = cross, 0 = circle. A real PS4 answers per
     * console, so the launcher's Menu confirmation (exmbo.ini menu_confirm_swap, run.py's
     * EXMBO_MENU_CONFIRM_SWAP) is the only thing that changes it: unset is cross, exactly what
     * every build answered before the option was wired. A value that is not "1" is not a swap. */
    int32_t enter=-1;
    assert(system_param(1000,&enter)==0 && enter==1);
    setenv("EXMBO_MENU_CONFIRM_SWAP","1",1);
    assert(system_param(1000,&enter)==0 && enter==0);
    setenv("EXMBO_MENU_CONFIRM_SWAP","0",1);
    assert(system_param(1000,&enter)==0 && enter==1);
    setenv("EXMBO_MENU_CONFIRM_SWAP","",1);
    assert(system_param(1000,&enter)==0 && enter==1);
    unsetenv("EXMBO_MENU_CONFIRM_SWAP");
    assert(system_param(1000,&enter)==0 && enter==1 && system_param(1000,NULL)==SYSTEM_PARAMETER);

    /* PSN sign-in dialog. Being online (module loaded) is not the same as being signed in: the
     * result is sampled once from the module's authenticated-user query when UpdateStatus
     * finishes the dialog. A logged-out user, an unreachable server or a refused password must
     * all report 1 ("not signed in"), never a fabricated 0. */
    SigninDialogParam siparam={sizeof(SigninDialogParam),1,{0,0}};
    SigninDialogParam sibad={32,1,{0,0}};
    SigninDialogResult sires;

    /* Contract errors, before and after Initialize. */
    assert(signin_open(&siparam)==DIALOG_NOT_INITIALIZED);
    assert(signin_get_status()==DIALOG_NOT_INITIALIZED);
    assert(signin_result(&sires)==DIALOG_NOT_INITIALIZED);
    assert(signin_init()==0);
    assert(signin_init()==SIGNIN_ALREADY_INITIALIZED);
    assert(signin_open(NULL)==DIALOG_ARG_NULL);
    assert(signin_open(&sibad)==DIALOG_PARAM_INVALID);
    assert(signin_result(NULL)==DIALOG_ARG_NULL);
    assert(signin_result(&sires)==DIALOG_NOT_FINISHED);
    assert(signin_close()==DIALOG_NOT_RUNNING);      /* initialized but never opened */
    assert(signin_term()==0);
    assert(signin_term()==DIALOG_NOT_INITIALIZED);

    /* Module loaded, server unreachable / password refused / logged out: not signed in. The
     * query is sampled at completion; GetStatus and GetResult do not mutate or requery. */
    online_active=1; online_authenticated=0; online_auth_queries=0;
    assert(signin_init()==0);
    assert(signin_open(&siparam)==0);
    assert(signin_get_status()==DIALOG_RUNNING);
    assert(signin_get_status()==DIALOG_RUNNING);     /* GetStatus is non-mutating */
    assert(signin_update_status()==DIALOG_FINISHED);
    assert(signin_get_status()==DIALOG_FINISHED);
    assert(online_auth_queries==1 && online_auth_user==1);
    memset(&sires,0xAA,sizeof(sires));
    assert(signin_result(&sires)==0);
    assert(sires.result==1);                             /* not signed in */
    assert(sires.reserved[0]==0 && sires.reserved[1]==0 && sires.reserved[2]==0);
    assert(signin_update_status()==DIALOG_FINISHED && online_auth_queries==1); /* no requery */
    assert(signin_result(&sires)==0 && sires.result==1); /* still the captured answer */
    assert(signin_close()==0);
    assert(signin_close()==DIALOG_NOT_RUNNING);
    assert(signin_term()==0);

    /* Authenticated: the same dialog reports 0 ("signed in"). */
    online_active=1; online_authenticated=1;
    assert(signin_init()==0 && signin_open(&siparam)==0 && signin_update_status()==DIALOG_FINISHED);
    assert(signin_result(&sires)==0 && sires.result==0);
    assert(signin_close()==0 && signin_term()==0);

    /* Reconnect: a logout between dialogs is seen by the next dialog, not by a cached result. */
    online_active=1; online_authenticated=0;
    assert(signin_init()==0 && signin_open(&siparam)==0 && signin_update_status()==DIALOG_FINISHED);
    assert(signin_result(&sires)==0 && sires.result==1);
    assert(signin_close()==0 && signin_term()==0);
    online_authenticated=1;
    assert(signin_init()==0 && signin_open(&siparam)==0 && signin_update_status()==DIALOG_FINISHED);
    assert(signin_result(&sires)==0 && sires.result==0);
    assert(signin_close()==0 && signin_term()==0);

    /* Module not loaded: no authenticated user even if a stale flag says otherwise. */
    online_active=0; online_authenticated=1;
    assert(signin_init()==0 && signin_open(&siparam)==0 && signin_update_status()==DIALOG_FINISHED);
    assert(signin_result(&sires)==0 && sires.result==1);
    assert(signin_close()==0 && signin_term()==0);
    online_active=1; online_authenticated=1;         /* leave the rest of the test as before */
    puts("services test: ok");
    return 0;
}
