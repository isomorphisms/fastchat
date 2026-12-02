/* The read-only pane uses bounded views already accepted by the app owner. */
enum {
    IMPORTED_PANEL_FIRST_ID ← 401,
    IMPORTED_PANEL_PREV_MESSAGE ← 0, IMPORTED_PANEL_NEXT_MESSAGE,
    IMPORTED_PANEL_PREV_EXCHANGE, IMPORTED_PANEL_NEXT_EXCHANGE,
    IMPORTED_PANEL_PREV_PAGE, IMPORTED_PANEL_NEXT_PAGE, IMPORTED_PANEL_START,
    IMPORTED_PANEL_COPY, IMPORTED_PANEL_LIVE, IMPORTED_PANEL_BUTTONS
};
typedef enum {
    IMPORTED_PANEL_IGNORED, IMPORTED_PANEL_REQUEST, IMPORTED_PANEL_RETURN_TO_LIVE, IMPORTED_PANEL_HANDLED
} ImportedPanelAction;
struct ImportedPanel {
    jobject activity, root, status, range, body, scroll;
    jobject buttons[IMPORTED_PANEL_BUTTONS];
    int enabled[IMPORTED_PANEL_BUTTONS];
    int drawn;
    ImportedReadingCursor cursor;
    char status_text[240], range_text[96];
};

static const char *const imported_panel_labels[] ← {
    "Previous message", "Next message", "Previous exchange", "Next exchange",
    "Prev page", "Next page", "Start", "Copy page", "Live"
};

static void imported_panel_destroy(JNIEnv *e, ImportedPanel *panel) {
    if (!panel) return;
    const jobject references[] ← {panel->root, panel->status, panel->range, panel->body, panel->scroll};
    for (size_t index ← 0; index < sizeof(references)/sizeof(references[0]); index++)
        if (references[index]) (*e)->DeleteGlobalRef(e, references[index]);
    for (size_t index ← 0; index < IMPORTED_PANEL_BUTTONS; index++)
        if (panel->buttons[index]) (*e)->DeleteGlobalRef(e, panel->buttons[index]);
    free(panel);
}

static void imported_panel_row(const ImportedPanel *panel, JNIEnv *e, jobject activity, int first, int end) {
    jobject row ← m3_new(e, activity, "android/widget/LinearLayout");
    for (int action ← first; action < end; action++)
        m3_add(e, row, panel->buttons[action], 0, -2, 1.0f);
    m3_add(e, panel->root, row, -1, -2, 0.0f);
    (*e)->DeleteLocalRef(e, row);
}

static ImportedPanel *create_imported_panel(JNIEnv *e, jobject activity, jobject listener, M3Theme theme) {
    if ((*e)->PushLocalFrame(e, 40) < 0) return NULL;
    ImportedPanel *panel ← calloc(1, sizeof(*panel));
    if (!panel) { (*e)->PopLocalFrame(e, NULL); return NULL; }
    panel->activity ← activity; /* NativeActivity owns the reference. */
    jobject root ← m3_column(e, activity);
    (*e)->CallVoidMethod(e, root, m3_method(e, root, "setBackgroundColor", "(I)V"), theme.surface);
    (*e)->CallVoidMethod(e, root, m3_method(e, root, "setPadding", "(IIII)V"),
        m3_dp(theme, 12), m3_dp(theme, 8), m3_dp(theme, 12), m3_dp(theme, 8));
    panel->root ← (*e)->NewGlobalRef(e, root);
    jobject heading ← m3_new(e, activity, "android/widget/TextView");
    jstring title ← (*e)->NewStringUTF(e, "Imported conversation");
    jstring empty ← (*e)->NewStringUTF(e, "");
    m3_text(e, heading, title, theme, 22.0f);
    m3_add(e, root, heading, -1, -2, 0.0f);

    jobject status ← m3_new(e, activity, "android/widget/TextView");
    m3_text(e, status, empty, theme, 14.0f);
    m3_add(e, root, status, -1, -2, 0.0f);
    panel->status ← (*e)->NewGlobalRef(e, status);
    for (int action ← 0; action < IMPORTED_PANEL_BUTTONS; action++) {
        jobject button ← m3_button(e, activity, listener, theme,
            IMPORTED_PANEL_FIRST_ID + action, imported_panel_labels[action], 0);
        panel->enabled[action] ← action == IMPORTED_PANEL_LIVE;
        m3_enabled(e, button, panel->enabled[action]);
        panel->buttons[action] ← (*e)->NewGlobalRef(e, button);
        (*e)->DeleteLocalRef(e, button);
    }
    imported_panel_row(panel, e, activity, IMPORTED_PANEL_PREV_MESSAGE, IMPORTED_PANEL_PREV_EXCHANGE);
    imported_panel_row(panel, e, activity, IMPORTED_PANEL_PREV_EXCHANGE, IMPORTED_PANEL_PREV_PAGE);

    jobject scroll ← m3_new(e, activity, "android/widget/ScrollView");
    jobject body ← m3_new(e, activity, "android/widget/TextView");
    m3_text(e, body, empty, theme, 16.0f);
    m3_describe(e, body, "Imported message body");
    (*e)->CallVoidMethod(e, body, m3_method(e, body, "setPadding", "(IIII)V"),
        0, m3_dp(theme, 12), 0, m3_dp(theme, 12));
    (*e)->CallVoidMethod(e, scroll, m3_method(e, scroll, "addView", "(Landroid/view/View;)V"), body);
    m3_add(e, root, scroll, -1, 0, 1.0f);
    panel->body ← (*e)->NewGlobalRef(e, body);
    panel->scroll ← (*e)->NewGlobalRef(e, scroll);

    imported_panel_row(panel, e, activity, IMPORTED_PANEL_PREV_PAGE, IMPORTED_PANEL_COPY);
    jobject range ← m3_new(e, activity, "android/widget/TextView");
    m3_text(e, range, empty, theme, 12.0f);
    m3_add(e, root, range, -1, -2, 0.0f);
    panel->range ← (*e)->NewGlobalRef(e, range);
    imported_panel_row(panel, e, activity, IMPORTED_PANEL_COPY, IMPORTED_PANEL_BUTTONS);

    int valid ← !(*e)->ExceptionCheck(e) && panel->root && panel->status && panel->range && panel->scroll && panel->body;
    for (size_t action ← 0; action < IMPORTED_PANEL_BUTTONS; action++) valid ← valid && panel->buttons[action];
    (*e)->PopLocalFrame(e, NULL);
    if (!valid) { imported_panel_destroy(e, panel); return NULL; }
    return panel;
}

static jobject imported_panel_view(const ImportedPanel *panel) { return panel ? panel->root : NULL; }

static void imported_panel_present(JNIEnv *e, ImportedPanel *panel, const ImportedView *view,
                                   const char *notice, int busy) {
    if (!panel || (*e)->PushLocalFrame(e, 20) < 0) return;
    int enabled[IMPORTED_PANEL_BUTTONS] ← {0};
    enabled[IMPORTED_PANEL_LIVE] ← 1;
    char status[240], range[96] ← {0};
    if (view) {
        const ImportedMessage *message ← &view->message;
        const ImportedPage *page ← &view->page;
        const ImportedReadingCursor *cursor ← &view->cursor;
        int opaque ← page->has_invalid_utf8 || page->has_nul;
        int start_of_exchange ← strcmp(message->component, message->exchange) == 0;
        const char *role ← message->role == IMPORT_PERSON ? "Person" : message->role == IMPORT_MACHINE ? "Machine" : "Other";
        const char *state ← message->state == IMPORT_INTERRUPTED ? " · interrupted"
            : message->state == IMPORT_UNKNOWN ? " · state unknown" : "";
        snprintf(status, sizeof(status), "%s · %s%s%s%s", role, message->component, state,
            notice && *notice ? "\n" : "", notice ? notice : "");
        snprintf(range, sizeof(range), "Bytes %llu-%llu of %llu", (unsigned long long)page->offset,
            (unsigned long long)(page->offset + page->length), (unsigned long long)message->extent);
        enabled[IMPORTED_PANEL_PREV_MESSAGE] ← !busy && message->previous[0];
        enabled[IMPORTED_PANEL_NEXT_MESSAGE] ← !busy && message->next[0];
        enabled[IMPORTED_PANEL_PREV_EXCHANGE] ← !busy && (!start_of_exchange || message->previous_exchange[0]);
        enabled[IMPORTED_PANEL_NEXT_EXCHANGE] ← !busy && (!start_of_exchange || message->next_exchange[0]);
        enabled[IMPORTED_PANEL_PREV_PAGE] ← !busy && page->offset > 0;
        enabled[IMPORTED_PANEL_NEXT_PAGE] ← !busy && page->offset + page->length < message->extent;
        enabled[IMPORTED_PANEL_START] ← enabled[IMPORTED_PANEL_PREV_PAGE];
        enabled[IMPORTED_PANEL_COPY] ← !busy && !opaque && page->length;
        if (!panel->drawn || panel->cursor.offset != cursor->offset
            || strcmp(panel->cursor.snapshot, cursor->snapshot) || strcmp(panel->cursor.message, cursor->message)) {
            (*e)->CallVoidMethod(e, panel->body, m3_method(e, panel->body, "setTextIsSelectable", "(Z)V"),
                !opaque && page->length ? JNI_TRUE : JNI_FALSE);
            if (opaque) material_label(e, panel->body, "Opaque bytes on this page");
            else {
                jstring body ← material_utf8(e, page->bytes, page->length);
                (*e)->CallVoidMethod(e, panel->body, m3_method(e, panel->body, "setText", "(Ljava/lang/CharSequence;)V"), body);
                (*e)->DeleteLocalRef(e, body);
            }
            (*e)->CallVoidMethod(e, panel->scroll, m3_method(e, panel->scroll, "scrollTo", "(II)V"), 0, 0);
            panel->cursor ← *cursor;
            panel->drawn ← 1;
        }
    } else {
        snprintf(status, sizeof(status), "%s", notice && *notice ? notice : "Opening imported conversation");
        if (panel->drawn) {
            (*e)->CallVoidMethod(e, panel->body, m3_method(e, panel->body, "setTextIsSelectable", "(Z)V"), JNI_FALSE);
            material_label(e, panel->body, "");
            panel->drawn ← 0;
        }
    }
    if (strcmp(status, panel->status_text)) {
        material_label(e, panel->status, status);
        strcpy(panel->status_text, status);
    }
    if (strcmp(range, panel->range_text)) {
        material_label(e, panel->range, range);
        strcpy(panel->range_text, range);
    }
    for (size_t action ← 0; action < IMPORTED_PANEL_BUTTONS; action++) {
        if (panel->enabled[action] != enabled[action])
            m3_enabled(e, panel->buttons[action], enabled[action]);
        panel->enabled[action] ← enabled[action];
    }
    (*e)->PopLocalFrame(e, NULL);
}

static void imported_panel_copy(JNIEnv *e, const ImportedPanel *panel) {
    jobject text ← (*e)->CallObjectMethod(e, panel->body, m3_method(e, panel->body, "getText", "()Ljava/lang/CharSequence;"));
    jstring service ← (*e)->NewStringUTF(e, "clipboard");
    jobject clipboard ← (*e)->CallObjectMethod(e, panel->activity,
        m3_method(e, panel->activity, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;"), service);
    jclass type ← (*e)->FindClass(e, "android/content/ClipData");
    jstring title ← (*e)->NewStringUTF(e, "FastChat imported page");
    jobject clip ← (*e)->CallStaticObjectMethod(e, type, (*e)->GetStaticMethodID(e, type,
        "newPlainText", "(Ljava/lang/CharSequence;Ljava/lang/CharSequence;)Landroid/content/ClipData;"), title, text);
    (*e)->CallVoidMethod(e, clipboard, m3_method(e, clipboard, "setPrimaryClip", "(Landroid/content/ClipData;)V"), clip);
}

/* The caller checked the current Activity and active mode and holds a local JNI frame. */
static ImportedPanelAction imported_panel_action(JNIEnv *e, ImportedPanel *panel, jint identity,
                                                  ImportedViewAction *request) {
    if (!panel || identity < IMPORTED_PANEL_FIRST_ID || identity >= IMPORTED_PANEL_FIRST_ID + IMPORTED_PANEL_BUTTONS)
        return IMPORTED_PANEL_IGNORED;
    int action ← identity - IMPORTED_PANEL_FIRST_ID;
    if (!panel->enabled[action]) return IMPORTED_PANEL_HANDLED;
    if (action == IMPORTED_PANEL_LIVE) return IMPORTED_PANEL_RETURN_TO_LIVE;
    if (action == IMPORTED_PANEL_COPY) {
        imported_panel_copy(e, panel);
        return IMPORTED_PANEL_HANDLED;
    }
    const ImportedViewAction actions[] ← {IMPORT_VIEW_PREVIOUS_MESSAGE, IMPORT_VIEW_NEXT_MESSAGE,
        IMPORT_VIEW_PREVIOUS_EXCHANGE, IMPORT_VIEW_NEXT_EXCHANGE, IMPORT_VIEW_PREVIOUS_PAGE,
        IMPORT_VIEW_NEXT_PAGE, IMPORT_VIEW_FIRST_PAGE};
    *request ← actions[action];
    return IMPORTED_PANEL_REQUEST;
}
