#include "app.h"
#include "resource.h"

static void *picker_object(UInt16 id)
{
    FormType *form = FrmGetActiveForm();
    return FrmGetObjectPtr(form, FrmGetObjectIndex(form, id));
}

static void picker_notice(const Char *text)
{
    FrmCustomAlert(SetupAlert, text, "", "");
}

void sd_picker_cards(App *app)
{
    app->cardCount = SD_CALL(app, storage_list_cards)(app->cardRefs, MAX_CARDS);
    Int16 selected = noListSelection;
    for (UInt16 i = 0; i < app->cardCount; ++i) {
        app->cardChoices[i] = app->cardLabels[i];
        if (SD_CALL(app, storage_card_label)(app->cardRefs[i], app->cardLabels[i], sizeof(app->cardLabels[i])) != storageOk)
            StrCopy(app->cardLabels[i], "SD card");
        if (app->cardRefs[i] == app->chosenCard) selected = i;
    }
    ListType *list = picker_object(CardList);
    ControlType *trigger = picker_object(CardTrigger);
    LstSetListChoices(list, app->cardChoices, app->cardCount);
    CtlSetEnabled(trigger, app->cardCount != 0);
    if (selected == noListSelection) app->chosenCard = vfsInvalidVolRef;
    LstSetSelection(list, selected);
    const Char *label = app->cardCount ? "Choose card" : "No card";
    if (app->editingFolder >= 0 && app->prefs.folders[app->editingFolder].saved.bound)
        label = "Saved card";
    if (selected != noListSelection) label = app->cardLabels[selected];
    CtlSetLabel(trigger, label);
}

static void parent_path(Char *path)
{
    Char *parent = path;
    for (Char *p = path; *p; ++p)
        if (*p == '/') parent = p;
    *parent = 0;
}

static Boolean child_path(const App *app, const Char *parent, const Char *name, Char *path)
{
    if (!name || StrChr(name, '/')) return false;
    UInt16 length = StrLen(parent);
    if (length + (length != 0) + StrLen(name) > STORAGE_DEST_MAX) return false;
    StrCopy(path, parent);
    if (length) path[length++] = '/';
    StrCopy(path + length, name);
    return SD_CALL(app, storage_destination_valid)(path);
}

void sd_picker_open(App *app, const Char *destination)
{
    SdFolderPicker *picker = &app->sdPicker;
    picker->volume = app->chosenCard;
    if (picker->volume == vfsInvalidVolRef) {
        const FolderDestination *saved = app->editingFolder >= 0 ?
            &app->prefs.folders[app->editingFolder].saved : NULL;
        if (saved && saved->bound) {
            for (UInt16 i = 0; i < app->cardCount; ++i) {
                if (!SD_CALL(app, storage_binding_matches)(app->cardRefs[i], saved->destination, &saved->binding)) continue;
                if (picker->volume != vfsInvalidVolRef) { picker->volume = vfsInvalidVolRef; break; }
                picker->volume = app->cardRefs[i];
            }
        } else if (app->cardCount == 1) picker->volume = app->cardRefs[0];
    }
    if (picker->volume == vfsInvalidVolRef) {
        picker_notice("Choose the SD card first.");
        return;
    }
    if (destination && *destination == '/') ++destination;
    picker->path[0] = 0;
    if (SD_CALL(app, storage_destination_valid)(destination)) StrCopy(picker->path, destination);
    picker->first = 0;
    FrmPopupForm(SdPickerForm);
}

static void draw_path(const Char *path)
{
    Char full[STORAGE_ROOT_MAX + 1];
    full[0] = '/';
    StrCopy(full + 1, path);
    UInt16 length = StrLen(full);
    Int16 width = 150, first = length;
    Boolean fits;
    FontID previous = FntSetFont(stdFont);
    FntCharsInWidth(full, &width, &first, &fits);
    WinDrawChars(full, first, 5, 19);
    if (!fits) WinDrawTruncChars(full + first, length - first, 5, 30, 150);
    FntSetFont(previous);
}

static void show_picker(App *app, Boolean opening)
{
    SdFolderPicker *picker = &app->sdPicker;
    StorageResult result;
    do {
        result = SD_CALL(app, storage_list_folders)(picker->volume, picker->path, picker->first,
                                     picker->names, &picker->count, &picker->more);
        if (!opening || result == storageOk || result == storageNoCard || !picker->path[0]) break;
        parent_path(picker->path);
    } while (true);
    Boolean ready = result == storageOk;
    if (!ready) picker->count = 0;
    for (UInt16 i = 0; i < picker->count; ++i) picker->choices[i] = picker->names[i];

    FormType *form = FrmGetActiveForm();
    UInt16 listIndex = FrmGetObjectIndex(form, SdPickerList);
    ListType *list = FrmGetObjectPtr(form, listIndex);
    if (!picker->count) FrmHideObject(form, listIndex);
    LstSetListChoices(list, picker->choices, picker->count);
    LstSetSelection(list, noListSelection);
    if (picker->count) FrmShowObject(form, listIndex);
    CtlSetEnabled(picker_object(SdPickerUpButton), picker->path[0] && picker->volume != vfsInvalidVolRef);
    CtlSetEnabled(picker_object(SdPickerPrevButton), ready && picker->first);
    CtlSetEnabled(picker_object(SdPickerNextButton), ready && picker->more);
    CtlSetEnabled(picker_object(SdPickerUseButton), ready && picker->path[0]);
    CtlSetEnabled(picker_object(SdPickerCreateButton), ready);

    RectangleType content = {{5, 18}, {150, 89}};
    WinEraseRectangle(&content, 0);
    FrmDrawForm(form);
    draw_path(picker->path);
    if (!picker->count) {
        const Char *text = ready ? "No subfolders" : SD_CALL(app, storage_error_text)(result);
        FontID previous = FntSetFont(stdFont);
        WinDrawTruncChars(text, StrLen(text), 5, 43, 150);
        FntSetFont(previous);
    }
}

static void change_path(App *app)
{
    app->sdPicker.first = 0;
    FieldType *name = picker_object(SdPickerNameField);
    FldDelete(name, 0, FldGetTextLength(name));
    show_picker(app, false);
}

Boolean sd_picker_event(App *app, EventPtr event, void (*apply)(App *, const Char *))
{
    SdFolderPicker *picker = &app->sdPicker;
    if (event->eType == frmOpenEvent || event->eType == frmUpdateEvent) {
        show_picker(app, event->eType == frmOpenEvent);
        return true;
    }
    Char next[STORAGE_DEST_MAX + 1];
    if (event->eType == lstSelectEvent && event->data.lstSelect.listID == SdPickerList) {
        Int16 row = event->data.lstSelect.selection;
        if (row >= 0 && row < (Int16)picker->count && child_path(app, picker->path, picker->names[row], next)) {
            StrCopy(picker->path, next);
            change_path(app);
        }
        return true;
    }
    if (event->eType != ctlSelectEvent) return false;
    switch (event->data.ctlSelect.controlID) {
    case SdPickerUpButton:
        parent_path(picker->path);
        change_path(app);
        return true;
    case SdPickerPrevButton:
        if (picker->first) picker->first -= STORAGE_FOLDER_PAGE;
        show_picker(app, false);
        return true;
    case SdPickerNextButton:
        if (picker->more) picker->first += STORAGE_FOLDER_PAGE;
        show_picker(app, false);
        return true;
    case SdPickerCreateButton: {
        const Char *name = FldGetTextPtr(picker_object(SdPickerNameField));
        if (!child_path(app, picker->path, name, next)) {
            picker_notice("Enter one folder name. The destination can be up to 63 characters.");
            return true;
        }
        StorageResult result = SD_CALL(app, storage_create_destination)(picker->volume, next);
        if (result != storageOk) picker_notice(SD_CALL(app, storage_error_text)(result));
        else {
            StrCopy(picker->path, next);
            change_path(app);
        }
        return true;
    }
    case SdPickerUseButton:
        if (picker->path[0] && picker->volume != vfsInvalidVolRef) apply(app, picker->path);
        return true;
    case SdPickerCancelButton:
        FrmReturnToForm(FolderForm);
        FrmUpdateForm(FolderForm, frmRedrawUpdateCode);
        return true;
    default:
        return false;
    }
}
