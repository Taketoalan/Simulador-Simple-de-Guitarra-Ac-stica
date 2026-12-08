/*
 * Guitarra Acústica - Simulador simple de guitarra acústica
 * GTK3 + PulseAudio (libpulse-simple)
 * Síntesis por algoritmo Karplus-Strong
 *
 * Compilar: make
 * Ejecutar: ./guitarra
 */

#include <gtk/gtk.h>
#include <pulse/simple.h>
#include <pulse/error.h>
#include <math.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <pthread.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <errno.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define SAMPLE_RATE 44100
#define MAX_CHORDS 24
#define NUM_STRINGS 6
#define MIX_SECONDS 4
#define MIX_LEN (SAMPLE_RATE * MIX_SECONDS)
#define STRUM_DELAY_MS 28

typedef struct {
    char name[16];
    /* fret per string: -1 = muted, 0 = open, 1.. = fret */
    int frets[NUM_STRINGS];
    guint keyval; /* GDK keyval assigned */
    char key_name[32];
} Chord;

typedef struct {
    float *buffer;
    int pos;
    int len;
    int active;
} StringVoice;

static float mix_buf[MIX_LEN];
static int mix_write_pos = 0;
static pthread_mutex_t mix_mutex = PTHREAD_MUTEX_INITIALIZER;
static volatile int audio_running = 1;
static double master_volume = 0.80;

/* Standard tuning MIDI-like frequencies for E2 A2 D3 G3 B3 E4 */
static const double string_base_freq[NUM_STRINGS] = {
    82.4069,  /* E2 */
    110.0000, /* A2 */
    146.8324, /* D3 */
    196.0000, /* G3 */
    246.9417, /* B3 */
    329.6276  /* E4 */
};

static Chord chords[MAX_CHORDS];
static int chord_count = 0;

/* UI globals */
static GtkWidget *chord_buttons[MAX_CHORDS];
static GtkWidget *chord_key_labels[MAX_CHORDS];
static GtkWidget *status_label = NULL;
static GtkWidget *main_window = NULL;

/* For key capture in config dialog */
static int capture_chord_index = -1;
static GtkWidget *capture_dialog = NULL;
static GtkWidget *capture_label = NULL;

static double fret_to_freq(int string_index, int fret) {
    return string_base_freq[string_index] * pow(2.0, fret / 12.0);
}

static void mix_add_samples(const float *samples, int count, int offset) {
    pthread_mutex_lock(&mix_mutex);
    for (int i = 0; i < count; i++) {
        int idx = (mix_write_pos + offset + i) % MIX_LEN;
        mix_buf[idx] += samples[i];
        /* soft clip */
        if (mix_buf[idx] > 1.0f) mix_buf[idx] = 1.0f;
        if (mix_buf[idx] < -1.0f) mix_buf[idx] = -1.0f;
    }
    pthread_mutex_unlock(&mix_mutex);
}

/* Karplus-Strong plucked string synthesis */
static void synth_pluck(double freq, double duration_sec, double velocity, float **out_samples, int *out_count) {
    int n = (int)(SAMPLE_RATE * duration_sec);
    if (n < 1) n = 1;
    int delay = (int)(SAMPLE_RATE / freq);
    if (delay < 2) delay = 2;

    float *ring = (float *)calloc((size_t)delay, sizeof(float));
    float *out = (float *)calloc((size_t)n, sizeof(float));
    if (!ring || !out) {
        free(ring);
        free(out);
        *out_samples = NULL;
        *out_count = 0;
        return;
    }

    /* fill with noise burst */
    for (int i = 0; i < delay; i++) {
        ring[i] = ((float)rand() / (float)RAND_MAX * 2.0f - 1.0f) * (float)velocity;
    }

    /* simple lowpass averaging with decay */
    double decay = 0.996;
    /* adjust decay slightly based on frequency for more natural sound */
    if (freq > 300.0) decay = 0.993;
    if (freq < 120.0) decay = 0.9975;

    int idx = 0;
    for (int i = 0; i < n; i++) {
        int next = (idx + 1) % delay;
        float sample = (ring[idx] + ring[next]) * 0.5f * (float)decay;
        ring[idx] = sample;
        out[i] = sample;
        idx = next;
        if (idx >= delay) idx = 0;
    }

    /* apply a small attack fade to avoid click */
    int attack = 20;
    if (attack > n) attack = n;
    for (int i = 0; i < attack; i++) {
        out[i] *= (float)i / (float)attack;
    }

    free(ring);
    *out_samples = out;
    *out_count = n;
}

static void play_chord(Chord *ch) {
    if (!ch) return;
    int offset = 0;
    int played = 0;
    for (int s = 0; s < NUM_STRINGS; s++) {
        int fret = ch->frets[s];
        if (fret < 0) continue; /* muted */
        double freq = fret_to_freq(s, fret);
        float *samples = NULL;
        int count = 0;
        /* slightly vary velocity/decay by string */
        double vel = 0.55 + 0.05 * (NUM_STRINGS - s);
        synth_pluck(freq, 3.5, vel, &samples, &count);
        if (samples && count > 0) {
            mix_add_samples(samples, count, offset);
            free(samples);
            played++;
        }
        offset += (SAMPLE_RATE * STRUM_DELAY_MS) / 1000;
    }
    if (played == 0) return;
}

/* Audio thread: continuously streams the mix buffer to PulseAudio */
static void *audio_thread_func(void *arg) {
    (void)arg;
    pa_simple *pa = NULL;
    int error = 0;
    pa_sample_spec ss;
    ss.format = PA_SAMPLE_S16LE;
    ss.rate = SAMPLE_RATE;
    ss.channels = 1;

    pa = pa_simple_new(NULL, "Virtual Guitar EX v1.09", PA_STREAM_PLAYBACK, NULL,
                       "playback", &ss, NULL, NULL, &error);
    if (!pa) {
        g_printerr("PulseAudio error: %s\n", pa_strerror(error));
        g_printerr("No se pudo abrir el dispositivo de audio.\n");
        return NULL;
    }

    int16_t outbuf[1024];
    while (audio_running) {
        pthread_mutex_lock(&mix_mutex);
        for (int i = 0; i < 1024; i++) {
            int idx = (mix_write_pos + i) % MIX_LEN;
            float v = mix_buf[idx] * (float)master_volume;
            /* decay the buffer after reading so notes fade out naturally */
            mix_buf[idx] *= 0.9995f;
            if (v > 1.0f) v = 1.0f;
            if (v < -1.0f) v = -1.0f;
            outbuf[i] = (int16_t)(v * 32767.0f);
        }
        mix_write_pos = (mix_write_pos + 1024) % MIX_LEN;
        pthread_mutex_unlock(&mix_mutex);

        if (pa_simple_write(pa, outbuf, sizeof(outbuf), &error) < 0) {
            g_printerr("PulseAudio write error: %s\n", pa_strerror(error));
            break;
        }
    }

    pa_simple_drain(pa, &error);
    pa_simple_free(pa);
    return NULL;
}

static const char *config_dir_path(void) {
    static char path[512];
    const char *home = getenv("HOME");
    if (!home) home = "/tmp";
    snprintf(path, sizeof(path), "%s/.config/guitarra_acustica", home);
    return path;
}

static const char *config_file_path(void) {
    static char path[1024];
    snprintf(path, sizeof(path), "%.1000s/config.ini", config_dir_path());
    return path;
}

static void ensure_config_dir(void) {
    char cmd[600];
    snprintf(cmd, sizeof(cmd), "mkdir -p '%s'", config_dir_path());
    int r = system(cmd);
    (void)r;
}

static void save_config(void) {
    ensure_config_dir();
    FILE *f = fopen(config_file_path(), "w");
    if (!f) return;
    fprintf(f, "# Guitarra Acustica config\n");
    fprintf(f, "master_volume=%.3f\n", master_volume);
    fprintf(f, "chord_count=%d\n", chord_count);
    for (int i = 0; i < chord_count; i++) {
        fprintf(f, "chord.%d.name=%s\n", i, chords[i].name);
        fprintf(f, "chord.%d.keyval=%u\n", i, chords[i].keyval);
        fprintf(f, "chord.%d.frets=%d,%d,%d,%d,%d,%d\n", i,
                chords[i].frets[0], chords[i].frets[1], chords[i].frets[2],
                chords[i].frets[3], chords[i].frets[4], chords[i].frets[5]);
    }
    fclose(f);
}


static void load_config(void) {
    FILE *f = fopen(config_file_path(), "r");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        /* trim newline */
        size_t ln = strlen(line);
        while (ln > 0 && (line[ln-1] == '\n' || line[ln-1] == '\r')) { line[ln-1] = '\0'; ln--; }
        if (line[0] == '#' || line[0] == '\0') continue;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        const char *key = line;
        const char *val = eq + 1;
        if (strcmp(key, "master_volume") == 0) {
            master_volume = atof(val);
            if (master_volume < 0.0) master_volume = 0.0;
            if (master_volume > 1.0) master_volume = 1.0;
        } else if (strncmp(key, "chord.", 6) == 0) {
            int idx = atoi(key + 6);
            if (idx < 0 || idx >= MAX_CHORDS) continue;
            const char *rest = strchr(key + 6, '.');
            if (!rest) continue;
            rest++; /* points to name/keyval/frets */
            if (strcmp(rest, "name") == 0) {
                strncpy(chords[idx].name, val, sizeof(chords[idx].name) - 1);
                chords[idx].name[sizeof(chords[idx].name)-1] = '\0';
                if (idx >= chord_count) chord_count = idx + 1;
            } else if (strcmp(rest, "keyval") == 0) {
                chords[idx].keyval = (guint)strtoul(val, NULL, 10);
                const char *kn = gdk_keyval_name(chords[idx].keyval);
                if (kn) {
                    strncpy(chords[idx].key_name, kn, sizeof(chords[idx].key_name)-1);
                    chords[idx].key_name[sizeof(chords[idx].key_name)-1] = '\0';
                } else {
                    snprintf(chords[idx].key_name, sizeof(chords[idx].key_name), "key%u", chords[idx].keyval);
                }
                if (idx >= chord_count) chord_count = idx + 1;
            } else if (strcmp(rest, "frets") == 0) {
                int f0=0,f1=0,f2=0,f3=0,f4=0,f5=0;
                if (sscanf(val, "%d,%d,%d,%d,%d,%d", &f0,&f1,&f2,&f3,&f4,&f5) == 6) {
                    chords[idx].frets[0]=f0; chords[idx].frets[1]=f1; chords[idx].frets[2]=f2;
                    chords[idx].frets[3]=f3; chords[idx].frets[4]=f4; chords[idx].frets[5]=f5;
                    if (idx >= chord_count) chord_count = idx + 1;
                }
            }
        }
    }
    fclose(f);
}

static void add_default_chord(const char *name, int f0,int f1,int f2,int f3,int f4,int f5, guint keyval) {
    if (chord_count >= MAX_CHORDS) return;
    Chord *c = &chords[chord_count++];
    memset(c, 0, sizeof(*c));
    strncpy(c->name, name, sizeof(c->name)-1);
    c->frets[0]=f0; c->frets[1]=f1; c->frets[2]=f2;
    c->frets[3]=f3; c->frets[4]=f4; c->frets[5]=f5;
    c->keyval = keyval;
    const char *kn = gdk_keyval_name(keyval);
    if (kn) strncpy(c->key_name, kn, sizeof(c->key_name)-1);
    else snprintf(c->key_name, sizeof(c->key_name), "key%u", keyval);
}

static void init_default_chords(void) {
    chord_count = 0;
    /* Common open chords. Frets order: E2 A2 D3 G3 B3 E4. -1 muted */
    add_default_chord("E",  0, 2, 2, 1, 0, 0, GDK_KEY_e);
    add_default_chord("A",  -1,0, 2, 2, 2, 0, GDK_KEY_a);
    add_default_chord("D",  -1,-1,0, 2, 3, 2, GDK_KEY_d);
    add_default_chord("G",  3, 2, 0, 0, 0, 3, GDK_KEY_g);
    add_default_chord("C",  -1,3, 2, 0, 1, 0, GDK_KEY_c);
    add_default_chord("Am", -1,0, 2, 2, 1, 0, GDK_KEY_m); /* m for A minor */
    add_default_chord("Em", 0, 2, 2, 0, 0, 0, GDK_KEY_n); /* n for E minor */
    add_default_chord("Dm", -1,-1,0, 2, 3, 1, GDK_KEY_f);
    add_default_chord("F",  1, 3, 3, 2, 1, 1, GDK_KEY_r);
    add_default_chord("A7", -1,0, 2, 0, 2, 0, GDK_KEY_q);
    add_default_chord("E7", 0, 2, 0, 1, 0, 0, GDK_KEY_w);
    add_default_chord("D7", -1,-1,0, 2, 1, 2, GDK_KEY_t);
    add_default_chord("B7", -1,2, 1, 2, 0, 2, GDK_KEY_b);
    add_default_chord("G7", 3, 2, 0, 0, 0, 1, GDK_KEY_h);
    add_default_chord("C7", -1,3, 2, 3, 1, 0, GDK_KEY_y);
}

static void update_status(const char *msg) {
    if (status_label) gtk_label_set_text(GTK_LABEL(status_label), msg);
}

static void refresh_chord_button_labels(void) {
    for (int i = 0; i < chord_count; i++) {
        if (chord_buttons[i]) {
            char buf[80];
            snprintf(buf, sizeof(buf), "%.15s\n[%.31s]", chords[i].name, chords[i].key_name);
            gtk_button_set_label(GTK_BUTTON(chord_buttons[i]), buf);
        }
        if (chord_key_labels[i]) {
            gtk_label_set_text(GTK_LABEL(chord_key_labels[i]), chords[i].key_name);
        }
    }
}

static void on_chord_button_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn;
    int idx = GPOINTER_TO_INT(user_data);
    if (idx < 0 || idx >= chord_count) return;
    play_chord(&chords[idx]);
    char msg[128];
    snprintf(msg, sizeof(msg), "Acorde: %s  (tecla: %s)", chords[idx].name, chords[idx].key_name);
    update_status(msg);
}

static gboolean unflash_button(gpointer data) {
    int idx = GPOINTER_TO_INT(data);
    if (idx >= 0 && idx < chord_count && chord_buttons[idx]) {
        gtk_widget_unset_state_flags(chord_buttons[idx], GTK_STATE_FLAG_ACTIVE);
    }
    return G_SOURCE_REMOVE;
}

/* We need a wrapper to flash+unflash; redefine key press to use it */
static gboolean on_key_press_main(GtkWidget *widget, GdkEventKey *event, gpointer user_data) {
    (void)widget; (void)user_data;
    if (capture_chord_index >= 0) return FALSE;

    /* ignore if a text entry or other input has focus? No text entries in main window */
    guint kv = gdk_keyval_to_lower(event->keyval);
    for (int i = 0; i < chord_count; i++) {
        guint ck = gdk_keyval_to_lower(chords[i].keyval);
        if (ck == kv && ck != 0) {
            if (chord_buttons[i]) {
                gtk_widget_set_state_flags(chord_buttons[i], GTK_STATE_FLAG_ACTIVE, FALSE);
                g_timeout_add(120, unflash_button, GINT_TO_POINTER(i));
            }
            play_chord(&chords[i]);
            char msg[128];
            snprintf(msg, sizeof(msg), "Acorde: %s  (tecla: %s)", chords[i].name, chords[i].key_name);
            update_status(msg);
            return TRUE;
        }
    }
    return FALSE;
}

static void on_capture_key_press(GtkWidget *widget, GdkEventKey *event, gpointer user_data) {
    (void)widget; (void)user_data;
    if (capture_chord_index < 0 || capture_chord_index >= chord_count) return;
    /* Ignore pure modifier keys */
    if (event->keyval == GDK_KEY_Shift_L || event->keyval == GDK_KEY_Shift_R ||
        event->keyval == GDK_KEY_Control_L || event->keyval == GDK_KEY_Control_R ||
        event->keyval == GDK_KEY_Alt_L || event->keyval == GDK_KEY_Alt_R ||
        event->keyval == GDK_KEY_Escape) {
        if (event->keyval == GDK_KEY_Escape) {
            /* cancel capture */
            capture_chord_index = -1;
            if (capture_dialog) gtk_widget_destroy(capture_dialog);
            capture_dialog = NULL;
        }
        return;
    }

    guint kv = gdk_keyval_to_lower(event->keyval);
    const char *kn = gdk_keyval_name(kv);
    chords[capture_chord_index].keyval = kv;
    if (kn) {
        strncpy(chords[capture_chord_index].key_name, kn, sizeof(chords[capture_chord_index].key_name)-1);
        chords[capture_chord_index].key_name[sizeof(chords[capture_chord_index].key_name)-1] = '\0';
    } else {
        snprintf(chords[capture_chord_index].key_name, sizeof(chords[capture_chord_index].key_name), "key%u", kv);
    }

    save_config();
    refresh_chord_button_labels();

    capture_chord_index = -1;
    if (capture_dialog) gtk_widget_destroy(capture_dialog);
    capture_dialog = NULL;
}

static void begin_capture_key(int chord_index) {
    capture_chord_index = chord_index;
    capture_dialog = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(capture_dialog), "Asignar tecla");
    gtk_window_set_transient_for(GTK_WINDOW(capture_dialog), GTK_WINDOW(main_window));
    gtk_window_set_modal(GTK_WINDOW(capture_dialog), TRUE);
    gtk_window_set_default_size(GTK_WINDOW(capture_dialog), 360, 120);
    gtk_window_set_position(GTK_WINDOW(capture_dialog), GTK_WIN_POS_CENTER_ON_PARENT);

    char msg[256];
    snprintf(msg, sizeof(msg),
             "Presiona una tecla para el acorde: %s\n\n(Esc para cancelar)",
             chords[chord_index].name);
    capture_label = gtk_label_new(msg);
    gtk_widget_set_margin_top(capture_label, 20);
    gtk_widget_set_margin_bottom(capture_label, 20);
    gtk_widget_set_margin_start(capture_label, 20);
    gtk_widget_set_margin_end(capture_label, 20);
    gtk_container_add(GTK_CONTAINER(capture_dialog), capture_label);

    g_signal_connect(capture_dialog, "key-press-event", G_CALLBACK(on_capture_key_press), NULL);
    g_signal_connect(capture_dialog, "destroy", G_CALLBACK(gtk_widget_destroyed), &capture_dialog);
    gtk_widget_show_all(capture_dialog);
}

typedef struct {
    GtkWidget *dialog;
    GtkWidget *name_entries[MAX_CHORDS];
    GtkWidget *fret_entries[MAX_CHORDS][NUM_STRINGS];
    GtkWidget *key_buttons[MAX_CHORDS];
} ConfigWidgets;

static void on_config_key_button(GtkButton *btn, gpointer user_data) {
    (void)btn;
    int idx = GPOINTER_TO_INT(user_data);
    begin_capture_key(idx);
}

static void on_config_add_chord(GtkButton *btn, gpointer user_data) {
    (void)btn;
    ConfigWidgets *cw = (ConfigWidgets *)user_data;
    if (chord_count >= MAX_CHORDS) return;
    /* Add a blank chord */
    char name[16];
    snprintf(name, sizeof(name), "N%d", chord_count + 1);
    add_default_chord(name, -1,0,0,0,0,0, GDK_KEY_space);
    chords[chord_count-1].keyval = 0;
    strcpy(chords[chord_count-1].key_name, "(sin)");
    save_config();
    /* Close and reopen config dialog is simplest */
    if (cw->dialog) gtk_widget_destroy(cw->dialog);
    /* reopen handled by user; keep simple */
}

static void on_config_save(GtkButton *btn, gpointer user_data) {
    (void)btn;
    ConfigWidgets *cw = (ConfigWidgets *)user_data;
    for (int i = 0; i < chord_count; i++) {
        if (cw->name_entries[i]) {
            const char *nm = gtk_entry_get_text(GTK_ENTRY(cw->name_entries[i]));
            if (nm && *nm) {
                strncpy(chords[i].name, nm, sizeof(chords[i].name)-1);
                chords[i].name[sizeof(chords[i].name)-1] = '\0';
            }
        }
        for (int s = 0; s < NUM_STRINGS; s++) {
            if (cw->fret_entries[i][s]) {
                const char *txt = gtk_entry_get_text(GTK_ENTRY(cw->fret_entries[i][s]));
                if (txt && *txt) {
                    if (txt[0] == 'x' || txt[0] == 'X' || txt[0] == '-') {
                        if (txt[0] == '-' && txt[1] == '1') chords[i].frets[s] = -1;
                        else if (txt[0] == 'x' || txt[0] == 'X') chords[i].frets[s] = -1;
                        else chords[i].frets[s] = atoi(txt);
                    } else {
                        chords[i].frets[s] = atoi(txt);
                    }
                    if (chords[i].frets[s] < -1) chords[i].frets[s] = -1;
                    if (chords[i].frets[s] > 24) chords[i].frets[s] = 24;
                }
            }
        }
    }
    save_config();
    refresh_chord_button_labels();
    update_status("Configuración guardada.");
    if (cw->dialog) gtk_widget_destroy(cw->dialog);
}

static void on_config_delete(GtkButton *btn, gpointer user_data) {
    (void)btn;
    int idx = GPOINTER_TO_INT(user_data);
    if (idx < 0 || idx >= chord_count) return;
    if (chord_count <= 1) {
        update_status("Debe quedar al menos un acorde.");
        return;
    }
    for (int j = idx; j < chord_count - 1; j++) {
        chords[j] = chords[j + 1];
    }
    chord_count--;
    save_config();
    refresh_chord_button_labels();
    update_status("Acorde eliminado. Reabre la configuración para ver cambios.");
}

static void rebuild_chord_grid_cb(GtkWidget *widget, gpointer user_data);
static void rebuild_chord_grid(void);

static void open_config_dialog(GtkButton *btn, gpointer user_data) {
    (void)btn; (void)user_data;

    GtkWidget *dialog = gtk_dialog_new_with_buttons(
        "Configuración de acordes",
        GTK_WINDOW(main_window),
        GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
        NULL, NULL);

    gtk_window_set_default_size(GTK_WINDOW(dialog), 760, 520);

    GtkWidget *content = gtk_dialog_get_content_area(GTK_DIALOG(dialog));
    gtk_container_set_border_width(GTK_CONTAINER(content), 8);

    GtkWidget *info = gtk_label_new(
        "Edita el nombre y los trastes de cada cuerda (E A D G B e). Usa -1 o X para cuerda apagada.\n"
        "Haz clic en 'Tecla' para asignar una tecla del teclado a un acorde.");
    gtk_label_set_xalign(GTK_LABEL(info), 0.0);
    gtk_box_pack_start(GTK_BOX(content), info, FALSE, FALSE, 6);

    GtkWidget *scrolled = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scrolled), GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_box_pack_start(GTK_BOX(content), scrolled, TRUE, TRUE, 4);

    GtkWidget *grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(grid), 4);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 6);
    gtk_container_add(GTK_CONTAINER(scrolled), grid);

    const char *headers[] = {"Acorde", "E2", "A2", "D3", "G3", "B3", "E4", "Tecla", "Asignar", "Borrar"};
    for (int c = 0; c < 10; c++) {
        GtkWidget *lbl = gtk_label_new(headers[c]);
        gtk_widget_set_hexpand(lbl, FALSE);
        gtk_grid_attach(GTK_GRID(grid), lbl, c, 0, 1, 1);
    }

    ConfigWidgets *cw = g_new0(ConfigWidgets, 1);
    cw->dialog = dialog;

    for (int i = 0; i < chord_count; i++) {
        GtkWidget *name_entry = gtk_entry_new();
        gtk_entry_set_text(GTK_ENTRY(name_entry), chords[i].name);
        gtk_entry_set_width_chars(GTK_ENTRY(name_entry), 6);
        gtk_grid_attach(GTK_GRID(grid), name_entry, 0, i + 1, 1, 1);
        cw->name_entries[i] = name_entry;

        for (int s = 0; s < NUM_STRINGS; s++) {
            GtkWidget *fe = gtk_entry_new();
            char buf[16];
            if (chords[i].frets[s] < 0) snprintf(buf, sizeof(buf), "X");
            else snprintf(buf, sizeof(buf), "%d", chords[i].frets[s]);
            gtk_entry_set_text(GTK_ENTRY(fe), buf);
            gtk_entry_set_width_chars(GTK_ENTRY(fe), 3);
            gtk_grid_attach(GTK_GRID(grid), fe, 1 + s, i + 1, 1, 1);
            cw->fret_entries[i][s] = fe;
        }

        GtkWidget *keylbl = gtk_label_new(chords[i].key_name);
        gtk_grid_attach(GTK_GRID(grid), keylbl, 7, i + 1, 1, 1);
        cw->key_buttons[i] = keylbl;

        GtkWidget *assign_btn = gtk_button_new_with_label("Tecla...");
        g_signal_connect(assign_btn, "clicked", G_CALLBACK(on_config_key_button), GINT_TO_POINTER(i));
        gtk_grid_attach(GTK_GRID(grid), assign_btn, 8, i + 1, 1, 1);

        GtkWidget *del_btn = gtk_button_new_with_label("X");
        g_signal_connect(del_btn, "clicked", G_CALLBACK(on_config_delete), GINT_TO_POINTER(i));
        gtk_grid_attach(GTK_GRID(grid), del_btn, 9, i + 1, 1, 1);
    }

    /* Action buttons */
    GtkWidget *action_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_box_pack_start(GTK_BOX(content), action_box, FALSE, FALSE, 6);

    GtkWidget *add_btn = gtk_button_new_with_label("Agregar acorde");
    g_signal_connect(add_btn, "clicked", G_CALLBACK(on_config_add_chord), cw);
    gtk_box_pack_start(GTK_BOX(action_box), add_btn, FALSE, FALSE, 0);

    GtkWidget *spacer = gtk_label_new("");
    gtk_box_pack_start(GTK_BOX(action_box), spacer, TRUE, TRUE, 0);

    GtkWidget *cancel_btn = gtk_button_new_with_label("Cancelar");
    g_signal_connect_swapped(cancel_btn, "clicked", G_CALLBACK(gtk_widget_destroy), dialog);
    gtk_box_pack_end(GTK_BOX(action_box), cancel_btn, FALSE, FALSE, 0);

    GtkWidget *save_btn = gtk_button_new_with_label("Guardar");
    g_signal_connect(save_btn, "clicked", G_CALLBACK(on_config_save), cw);
    gtk_box_pack_end(GTK_BOX(action_box), save_btn, FALSE, FALSE, 0);

    g_signal_connect_swapped(dialog, "destroy", G_CALLBACK(g_free), cw);

    gtk_widget_show_all(dialog);
    /* Rebuild grid after destroy to reflect added/removed/renamed chords */
    g_signal_connect(dialog, "destroy", G_CALLBACK(rebuild_chord_grid_cb), NULL);
}

static GtkWidget *chord_grid = NULL;
static GtkWidget *main_box = NULL;

static void rebuild_chord_grid_cb(GtkWidget *widget, gpointer user_data) {
    (void)widget; (void)user_data;
    rebuild_chord_grid();
}

static void rebuild_chord_grid(void) {
    if (!main_box) return;

    if (chord_grid) {
        gtk_widget_destroy(chord_grid);
        chord_grid = NULL;
    }
    for (int i = 0; i < MAX_CHORDS; i++) {
        chord_buttons[i] = NULL;
        chord_key_labels[i] = NULL;
    }

    chord_grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(chord_grid), 8);
    gtk_grid_set_column_spacing(GTK_GRID(chord_grid), 8);
    gtk_widget_set_margin_top(chord_grid, 10);
    gtk_widget_set_margin_bottom(chord_grid, 10);
    gtk_widget_set_margin_start(chord_grid, 10);
    gtk_widget_set_margin_end(chord_grid, 10);

    int cols = 6;
    for (int i = 0; i < chord_count; i++) {
        char buf[80];
        snprintf(buf, sizeof(buf), "%.15s\n[%.31s]", chords[i].name, chords[i].key_name);
        GtkWidget *btn = gtk_button_new_with_label(buf);
        gtk_widget_set_size_request(btn, 100, 70);
        g_signal_connect(btn, "clicked", G_CALLBACK(on_chord_button_clicked), GINT_TO_POINTER(i));
        chord_buttons[i] = btn;
        int row = i / cols;
        int col = i % cols;
        gtk_grid_attach(GTK_GRID(chord_grid), btn, col, row, 1, 1);
    }

    /* Insert chord_grid before the status label (status_label is last in main_box) */
    gtk_box_pack_start(GTK_BOX(main_box), chord_grid, TRUE, TRUE, 0);
    /* Reorder so status label stays at bottom: status_label was already packed;
       easier to just repack by removing and re-adding status */
    if (status_label) {
        g_object_ref(status_label);
        gtk_container_remove(GTK_CONTAINER(main_box), status_label);
        gtk_box_pack_end(GTK_BOX(main_box), status_label, FALSE, FALSE, 6);
        g_object_unref(status_label);
    }

    gtk_widget_show_all(chord_grid);
}

static void on_volume_changed(GtkRange *range, gpointer user_data) {
    (void)user_data;
    master_volume = gtk_range_get_value(range);
    save_config();
}

static void on_strum_all(GtkButton *btn, gpointer user_data) {
    (void)btn; (void)user_data;
    /* strum all open strings */
    Chord open;
    memset(&open, 0, sizeof(open));
    strcpy(open.name, "Open");
    for (int i = 0; i < NUM_STRINGS; i++) open.frets[i] = 0;
    play_chord(&open);
    update_status("Cuerdas al aire (E A D G B E)");
}

static void on_stop_sound(GtkButton *btn, gpointer user_data) {
    (void)btn; (void)user_data;
    pthread_mutex_lock(&mix_mutex);
    memset(mix_buf, 0, sizeof(mix_buf));
    pthread_mutex_unlock(&mix_mutex);
    update_status("Sonido detenido.");
}

static void activate(GtkApplication *app, gpointer user_data) {
    (void)user_data;

    main_window = gtk_application_window_new(app);
    gtk_window_set_title(GTK_WINDOW(main_window), "Guitarra Acústica");
    gtk_window_set_default_size(GTK_WINDOW(main_window), 760, 480);
    gtk_window_set_position(GTK_WINDOW(main_window), GTK_WIN_POS_CENTER);

    main_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_container_set_border_width(GTK_CONTAINER(main_box), 10);
    gtk_container_add(GTK_CONTAINER(main_window), main_box);

    /* Title */
    GtkWidget *title = gtk_label_new(NULL);
    gtk_label_set_markup(GTK_LABEL(title),
        "<span size='xx-large' weight='bold'>Guitarra Acústica</span>\n"
        "<span size='small'>Haz clic en un acorde o usa las teclas asignadas. Puedes cambiar la configuración de teclas.</span>");
    gtk_label_set_justify(GTK_LABEL(title), GTK_JUSTIFY_CENTER);
    gtk_box_pack_start(GTK_BOX(main_box), title, FALSE, FALSE, 4);

    /* Toolbar row */
    GtkWidget *toolbar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_box_pack_start(GTK_BOX(main_box), toolbar, FALSE, FALSE, 4);

    GtkWidget *strum_btn = gtk_button_new_with_label("Rasgueo al aire");
    g_signal_connect(strum_btn, "clicked", G_CALLBACK(on_strum_all), NULL);
    gtk_box_pack_start(GTK_BOX(toolbar), strum_btn, FALSE, FALSE, 0);

    GtkWidget *stop_btn = gtk_button_new_with_label("Silenciar");
    g_signal_connect(stop_btn, "clicked", G_CALLBACK(on_stop_sound), NULL);
    gtk_box_pack_start(GTK_BOX(toolbar), stop_btn, FALSE, FALSE, 0);

    GtkWidget *config_btn = gtk_button_new_with_label("Configurar acordes / teclas");
    g_signal_connect(config_btn, "clicked", G_CALLBACK(open_config_dialog), NULL);
    gtk_box_pack_start(GTK_BOX(toolbar), config_btn, FALSE, FALSE, 0);

    /* Volume */
    GtkWidget *vol_label = gtk_label_new("Volumen:");
    gtk_box_pack_start(GTK_BOX(toolbar), vol_label, FALSE, FALSE, 4);
    GtkWidget *vol_scale = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0.0, 1.0, 0.01);
    gtk_range_set_value(GTK_RANGE(vol_scale), master_volume);
    gtk_widget_set_size_request(vol_scale, 160, -1);
    gtk_scale_set_draw_value(GTK_SCALE(vol_scale), FALSE);
    g_signal_connect(vol_scale, "value-changed", G_CALLBACK(on_volume_changed), NULL);
    gtk_box_pack_start(GTK_BOX(toolbar), vol_scale, FALSE, FALSE, 0);

    /* Spacer then hint */
    GtkWidget *hint = gtk_label_new("Tip: usa el teclado para tocar acordes");
    gtk_widget_set_halign(hint, GTK_ALIGN_END);
    gtk_box_pack_end(GTK_BOX(toolbar), hint, FALSE, FALSE, 0);

    /* Chord grid area (built by rebuild_chord_grid) */
    status_label = gtk_label_new("Listo. Toca un acorde con el mouse o el teclado.");
    gtk_label_set_xalign(GTK_LABEL(status_label), 0.0);
    gtk_box_pack_end(GTK_BOX(main_box), status_label, FALSE, FALSE, 6);

    rebuild_chord_grid();

    g_signal_connect(main_window, "key-press-event", G_CALLBACK(on_key_press_main), NULL);

    gtk_widget_show_all(main_window);
}

int main(int argc, char *argv[]) {
    srand((unsigned int)time(NULL));

    /* Defaults, then load saved config if present */
    init_default_chords();
    load_config();

    /* Start audio thread */
    pthread_t audio_thread;
    if (pthread_create(&audio_thread, NULL, audio_thread_func, NULL) != 0) {
        fprintf(stderr, "No se pudo iniciar el hilo de audio\n");
        return 1;
    }

    GtkApplication *app = gtk_application_new("com.example.guitarraacustica", G_APPLICATION_FLAGS_NONE);
    g_signal_connect(app, "activate", G_CALLBACK(activate), NULL);
    int status = g_application_run(G_APPLICATION(app), argc, argv);
    g_object_unref(app);

    /* Stop audio */
    audio_running = 0;
    pthread_join(audio_thread, NULL);
    save_config();
    return status;
}
