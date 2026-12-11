#ifndef PALMSYNCTHING_APP_H
#define PALMSYNCTHING_APP_H

#include <PalmOS.h>
#include <AlarmMgr.h>
#include <PceNativeCall.h>
#include "discovery.h"
#include "job.h"
#include "qr_armlet.h"
#include "sync_activity.h"

#define APP_CREATOR 'PSyn'
#define APP_STATE 1
#ifdef PALMSYNCTHING_EMULATOR_TEST
#define SETTINGS_PREF 101
#define IDENTITY_PREF 102
#define PRESENCE_PREF 103
#define NAMES_PREF 104
#define FOLDER_LABELS_PREF 105
#else
#define SETTINGS_PREF 1
#define IDENTITY_PREF 2
#define PRESENCE_PREF 3
#define NAMES_PREF 4
#define FOLDER_LABELS_PREF 5
#endif
#define PRESENCE_PREF_VERSION 1
#define NAMES_PREF_VERSION 1
#define FOLDER_LABELS_PREF_VERSION 1
#define IDENTITY_PREF_VERSION 2
#define PREF_VERSION 6
#define MAX_PEERS 6
#define NO_PEER 255
#define MAX_CARDS 4
#define PEER_FILE "/PALMSYNC.TXT"
#define PEER_FILE_HEADER "PalmSyncthing Peer 1"
#define PEER_FILE_MAX 128
#define MAX_DISCOVERED_PEERS 6
#define AUTO_SYNC_INTERVAL 300UL

typedef struct {
    Char id[SYNC_FOLDER_MAX + 1];
    Char destination[STORAGE_DEST_MAX + 1];
    Boolean bound;
    StorageBinding binding;
    UInt8 bindingScope[16];
} FolderDestination;

typedef struct {
    FolderDestination saved;
    UInt8 peer;
} FolderPrefs;

typedef struct {
    UInt8 id[32];
    Char address[PEER_ADDRESS_SIZE];
} PairedPeer;

typedef struct {
    UInt32 lastSuccess;
    Boolean manualOnly;
    UInt8 versioning : 2;
    UInt8 direction : 2;
} FolderOptions;

typedef struct {
    UInt16 count, peerCount;
    PairedPeer peers[MAX_PEERS];
    FolderPrefs folders[SYNC_MAX_FOLDERS];
    FolderOptions folderOptions[SYNC_MAX_FOLDERS];
} AppPrefs;

typedef struct {
    UInt8 scope[sizeof(((FolderDestination *)0)->bindingScope)];
    Char name[BEP_FOLDER_LABEL_MAX + 1];
} FolderLabel;

typedef struct {
    Char local[SYNC_DEVICE_NAME_MAX + 1];
    struct {
        Char learned[SYNC_DEVICE_NAME_MAX + 1];
        Char alias[SYNC_DEVICE_NAME_MAX + 1];
    } peers[MAX_PEERS];
} DeviceNames;

typedef struct {
    UInt16 volume, count;
    UInt32 first;
    Boolean more;
    Char path[STORAGE_DEST_MAX + 1];
    Char names[STORAGE_FOLDER_PAGE][STORAGE_DEST_MAX + 1];
    Char *choices[STORAGE_FOLDER_PAGE];
} SdFolderPicker;

typedef struct {
    AppPrefs prefs;
    FolderLabel folderLabels[SYNC_MAX_FOLDERS];
    SyncIdentity identity;
    DeviceQrRequest deviceQr;
    SyncSettings settings;
    SyncJob *job;
    SyncSettings presenceSettings;
    SyncJob *presence;
    UInt16 indexGeneration, scanPending, liveCount;
    /* Both maps contain preference indices. A live session retains its
     * original slot order while manual passes can change the queue. */
    UInt8 order[SYNC_MAX_FOLDERS], liveOrder[SYNC_MAX_FOLDERS];
    Boolean livePass;
    UInt16 presencePeer; /* Saved slot plus one; zero disables presence. */
    Boolean presenceWait, presenceConnected;
    UInt32 presenceSince;
    Char presenceError[152];
    SyncJob *offersJob;
    SyncSettings offersSettings;
    SyncFolderOffer offers[SYNC_MAX_OFFERS];
    Char *offerChoices[SYNC_MAX_OFFERS];
    SyncFolderOffer offeredFolder;
    Int16 offeredPeer;
    Boolean applyOffer;
    Boolean autoSync, autoSyncPaused, autoSyncWait;
    Boolean wokeUp, cardMounted;
    UInt32 autoSyncSince;
    MemHandle uiHandle;
    const UInt8 *ui;
    SyncHistory history;
    SyncHistoryEntry historyRun;
    UInt32 historyTick;
    SyncPhase historyPhase;
    UInt16 historyPage;
    SyncSchedule schedule;
    Boolean scheduleDue, scheduledRun;
    SyncRandom pairingRandom;
    PalmTlsStylusSample *stylusSamples;
    MemHandle stylusArmlet;
    NativeFuncType *readStylus;
    UInt16 stylusCount, stylusPoints, stylusStrokeStart;
    Boolean stylusDown;
    Boolean stylusPoll;
    Coord stylusX, stylusY;
    Boolean discoveryLoaded, discoveryOpen, discoveryListening;
    UInt16 discoveryNet;
    NetSocketRef discoverySocket;
    UInt32 discoveryStart;
    const Char *discoveryStatus;
    UInt16 discoveryCount;
    DiscoveryPeer discovered[MAX_DISCOVERED_PEERS];
    Char discoveryRows[MAX_DISCOVERED_PEERS][32];
    Char *discoveryChoices[MAX_DISCOVERED_PEERS];
    SyncFolder queue[SYNC_MAX_FOLDERS];
    Char status[152];
    Char report[SYNC_REPORT_SIZE];
    Char *shownReport;
    DeviceNames names;
    UInt32 versionStamp;
    Char versionPath[STORAGE_PATH_MAX + 1];
    Boolean namingLocal;
    UInt32 peerLastConnected[MAX_PEERS];
    Boolean notedPeerConnection;
    Char peerLabels[MAX_PEERS][32];
    Char *peerChoices[MAX_PEERS];
    Int16 editingPeer, chosenPeer, selectedPeer;
    UInt16 nextFolder, groupEnd, activePeer;
    Char lastFile[STORAGE_PATH_MAX + 1];
    Boolean completed, redraw;
    Boolean previewSync;
    UInt16 tab, activeFolder, endFolder;
    UInt16 batchDone, batchFailed, batchPartial;
    Boolean batch, stopped, foldersFinished;
    Int16 selectedFolder, editingFolder;
    UInt16 chosenCard;
    SdFolderPicker sdPicker;
    Char folderRows[SYNC_MAX_FOLDERS][32];
    Char *folderChoices[SYNC_MAX_FOLDERS];
    Char folderStatus[SYNC_MAX_FOLDERS][152];
    Char folderReport[SYNC_MAX_FOLDERS][SYNC_REPORT_SIZE];
    UInt32 paintTick;
    Char cardLabels[MAX_CARDS][24];
    Char *cardChoices[MAX_CARDS];
    UInt16 cardRefs[MAX_CARDS];
    UInt16 cardCount;
} App;

static inline Boolean SelectedPresence(const App *app)
{
    return app->selectedPeer >= 0 && app->presencePeer == (UInt16)(app->selectedPeer + 1);
}

typedef void DashboardText(const Char *, Coord, Coord, Coord, FontID);
typedef void DashboardBar(Coord, UInt16, Boolean, UInt32);
typedef UInt16 DashboardRatio(UInt32, UInt32, UInt16);
typedef const Char *DashboardName(const App *, UInt16);
void dashboard_draw(App *app, const SyncProgress *progress, DashboardText *text, DashboardBar *bar,
                    DashboardRatio *ratio, DashboardName *name);
void activity_load(App *app);
void activity_finish(App *app, SyncResult result);
Boolean activity_form(App *app, EventPtr event);
void activity_alarm(App *app, UInt16 command, SysAlarmTriggeredParamType *alarm);
void activity_allow_stylus_seed(App *app, Boolean allowed);
void sd_picker_open(App *app, const Char *destination);
Boolean sd_picker_event(App *app, EventPtr event, void (*apply)(App *, const Char *));
void sd_picker_cards(App *app);

#define UI_ENTRY_dashboard_draw 72
#define UI_ENTRY_activity_load 76
#define UI_ENTRY_activity_finish 80
#define UI_ENTRY_activity_form 84
#define UI_ENTRY_activity_alarm 88
#define UI_ENTRY_activity_allow_stylus_seed 92
#define UI_ENTRY_sd_picker_open 96
#define UI_ENTRY_sd_picker_event 100
#define UI_ENTRY_storage_bind 104
#define UI_ENTRY_sd_picker_cards 108
#define UI_CALL_AT(base, native) ((__typeof__(&native))((base) + UI_ENTRY_##native))
#define UI_CALL(app, native) UI_CALL_AT((app)->ui, native)

#endif
