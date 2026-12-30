/*
 * Workspace Menu - button + drop-down, independent of the panel.
 *
 * Reading the workspace state goes through libwnck.
 *
 * Changing it is a small negotiation, because in an Xfce session three
 * programs keep the workspaces in sync and they react to each other:
 *
 *   - xfwm4 owns the number of workspaces. It follows both the EWMH request
 *     and its xfconf setting /general/workspace_count.
 *   - xfsettingsd owns the names. It publishes /general/workspace_names from
 *     xfconf as _NET_DESKTOP_NAMES, and every time the names change it also
 *     saves the workspace count *it currently sees* back to xfconf.
 *
 * That last habit means a count change must never be in flight while names
 * are written: xfsettingsd would save the old count and xfwm4 would obey it,
 * undoing the change. So every change is applied in order - count first, wait
 * for the window manager, then names - and checked again a moment later (see
 * "Applying changes" below).
 */
#define WNCK_I_KNOW_THIS_IS_UNSTABLE
#include <libwnck/libwnck.h>
#include <xfconf/xfconf.h>
#include <gdk/gdkkeysyms.h>
#include <gdk/gdkx.h>

#include "workspace-menu.h"

#define XFWM_CHANNEL    "xfwm4"
#define PROP_COUNT      "/general/workspace_count"
#define PROP_NAMES      "/general/workspace_names"

/* A click on the button while the drop-down is open first closes it (focus
 * moves away) and then toggles the button: don't reopen in that case. */
#define REOPEN_GUARD_USEC (250 * 1000)

/* how a change is paced, see change_step() */
#define SEED_DELAY_MS   120
#define COUNT_WAIT_MS  1000
#define SETTLE_MS       400
#define MAX_ATTEMPTS      4

/* After moving the workspace you are on, the window manager may hand the
 * keyboard to a window there; the drop-down takes it back for this long. */
#define KEEP_OPEN_USEC  (700 * 1000)
#define FOCUS_CHECK_MS   60

#define BUTTON_MAX_CHARS 24
#define ROW_MAX_CHARS    32
#define CONFIRM_MAX_CHARS 16

struct _WorkspaceMenu
{
  GtkWidget     *button;
  GtkWidget     *label;
  WnckScreen    *screen;
  XfconfChannel *channel;

  GtkWidget     *popup;
  GtkWidget     *list;
  GtkWidget     *add_stack;
  GtkWidget     *add_entry;

  WorkspaceMenuPositionFunc position_func;
  gpointer                  position_data;

  guint    refresh_id;
  gint64   hidden_at;
  guint    focus_check_id;
  gint64   keep_open_until;
  gint     focus_after;     /* row to focus after the next rebuild, or -1 */

  /* a row being dragged to a new place */
  GtkGesture *drag;
  struct _Row *drag_row;
  gdouble     drag_y;
  gboolean    dragging;
  gint64      dropped_at;

  /* a workspace we asked for and want to jump to once it exists */
  gint     pending_index;
  guint32  pending_time;

  /* the change being applied: what the workspaces should end up as */
  gint     want_count;      /* -1 when nothing is being applied */
  gchar  **want_names;
  guint    change_id;       /* timeout for the next step */
  gint     count_requests;
  gint     name_writes;
  gboolean awaiting_count;
  gboolean confirmed;
  gboolean publish_names;   /* nobody turns saved names into visible ones */
};

typedef struct _Row
{
  WorkspaceMenu *self;
  gint           index;     /* the workspace this row stands for */
  gint           position;  /* where the row is shown; differs while dragged */
  GtkWidget     *row;
  GtkWidget     *stack;
  GtkWidget     *entry;
  GtkWidget     *confirm_label;
  GtkWidget     *confirm_button;
} Row;

static void popup_hide    (WorkspaceMenu *self);
static void queue_refresh (WorkspaceMenu *self);

/* ------------------------------------------------------------------------ */
/* Workspace state                                                          */
/* ------------------------------------------------------------------------ */

static gint
workspace_count (WorkspaceMenu *self)
{
  return wnck_screen_get_workspace_count (self->screen);
}

static gint
active_index (WorkspaceMenu *self)
{
  WnckWorkspace *ws = wnck_screen_get_active_workspace (self->screen);

  return ws != NULL ? wnck_workspace_get_number (ws) : -1;
}

static const gchar *
workspace_name (WorkspaceMenu *self, gint index)
{
  WnckWorkspace *ws = wnck_screen_get_workspace (self->screen, index);

  return ws != NULL ? wnck_workspace_get_name (ws) : "";
}

static gboolean
uses_xfwm (WorkspaceMenu *self)
{
  const gchar *wm = wnck_screen_get_window_manager_name (self->screen);

  return self->channel != NULL && wm != NULL
         && g_ascii_strcasecmp (wm, "Xfwm4") == 0;
}

/* Windows the user would recognise as "being on" that workspace. */
static gint
count_windows (WorkspaceMenu *self, gint index)
{
  GList *l;
  gint   n = 0;

  for (l = wnck_screen_get_windows (self->screen); l != NULL; l = l->next)
    {
      WnckWorkspace *ws = wnck_window_get_workspace (l->data);

      if (ws != NULL
          && wnck_workspace_get_number (ws) == index
          && !wnck_window_is_skip_tasklist (l->data))
        n++;
    }

  return n;
}

/* The name to show and to start changes from. While a change is still being
 * applied, its goal is the truth: the window manager is just not there yet. */
static const gchar *
shown_name (WorkspaceMenu *self, gint index)
{
  if (self->want_names != NULL
      && self->want_count == workspace_count (self)
      && index >= 0 && index < (gint) g_strv_length (self->want_names))
    return self->want_names[index];

  return workspace_name (self, index);
}

/* One name per workspace, plus room for one more. */
static gchar **
current_names (WorkspaceMenu *self)
{
  gint    n = workspace_count (self);
  gchar **names = g_new0 (gchar *, n + 2);
  gint    i;

  for (i = 0; i < n; i++)
    names[i] = g_strdup (shown_name (self, i));

  return names;
}

/*
 * Long names are cut by hand instead of letting labels do it: a label that
 * shortens itself reports a minimum width of next to nothing, and both the
 * panel (sizing the button) and the drop-down placement go by the minimum.
 */
static gchar *
shorten (const gchar *name, glong max_chars)
{
  gchar *start, *result;

  if (g_utf8_strlen (name, -1) <= max_chars)
    return g_strdup (name);

  start = g_utf8_substring (name, 0, max_chars - 1);
  result = g_strconcat (g_strchomp (start), "…", NULL);
  g_free (start);

  return result;
}

static gchar *
default_name (gint index)
{
  return g_strdup_printf ("Workspace %d", index + 1);
}

/* Trimmed copy of what the user typed, or a default if they typed nothing. */
static gchar *
clean_name (const gchar *typed, gint index)
{
  gchar *name = g_strstrip (g_strdup (typed != NULL ? typed : ""));

  if (*name == '\0')
    {
      g_free (name);
      name = default_name (index);
    }

  return name;
}

static void
do_switch (WorkspaceMenu *self, gint index, guint32 time)
{
  WnckWorkspace *ws = wnck_screen_get_workspace (self->screen, index);

  if (ws != NULL)
    wnck_workspace_activate (ws, time);
}

/* ------------------------------------------------------------------------ */
/* Applying changes                                                         */
/* ------------------------------------------------------------------------ */

/* Do the workspaces carry the wanted names by now? */
static gboolean
names_visible (WorkspaceMenu *self)
{
  gint n = workspace_count (self);
  gint i;

  for (i = 0; i < n && self->want_names[i] != NULL; i++)
    if (g_strcmp0 (self->want_names[i], workspace_name (self, i)) != 0)
      return FALSE;

  return TRUE;
}

/* Are exactly the wanted names what Xfce will restore at the next login? */
static gboolean
names_saved (WorkspaceMenu *self)
{
  gchar    **saved;
  gboolean   same;

  if (!uses_xfwm (self))
    return TRUE;

  saved = xfconf_channel_get_string_list (self->channel, PROP_NAMES);
  same = saved != NULL
         && g_strv_equal ((const gchar * const *) saved,
                          (const gchar * const *) self->want_names);
  g_strfreev (saved);

  return same;
}

/* Saves the wanted names where Xfce keeps them. Outside Xfce, or when that
 * turned out to have no effect, puts them on the root window ourselves. */
static void
write_names (WorkspaceMenu *self)
{
  if (uses_xfwm (self))
    xfconf_channel_set_string_list (self->channel, PROP_NAMES,
                                    (const gchar * const *) self->want_names);

  if (self->publish_names || !uses_xfwm (self))
    {
      GString *list = g_string_new (NULL);
      gint     i;

      for (i = 0; self->want_names[i] != NULL; i++)
        {
          g_string_append (list, self->want_names[i]);
          g_string_append_c (list, '\0');
        }
      gdk_property_change (gdk_get_default_root_window (),
                           gdk_atom_intern_static_string ("_NET_DESKTOP_NAMES"),
                           gdk_atom_intern_static_string ("UTF8_STRING"),
                           8, GDK_PROP_MODE_REPLACE,
                           (const guchar *) list->str, list->len);
      g_string_free (list, TRUE);
    }
}

static void
change_finish (WorkspaceMenu *self)
{
  if (self->change_id != 0)
    g_source_remove (self->change_id);
  self->change_id = 0;
  self->awaiting_count = FALSE;
  self->want_count = -1;
  g_clear_pointer (&self->want_names, g_strfreev);
}

/* A change ran its course: show what the workspaces really are now. */
static void
change_done (WorkspaceMenu *self)
{
  change_finish (self);
  queue_refresh (self);
}

/*
 * One step towards want_count / want_names. Runs again whenever the window
 * manager reports a new workspace count, and on a timer otherwise:
 *
 *   1. wrong count: ask the window manager, wait for it
 *   2. right count: save it (nothing else is changing it now), then
 *      wrong names: write them, look again after things settle
 *   3. all as wanted: look once more, in case another program's late write
 *      undid something, then stop
 */
static gboolean
change_step (gpointer data)
{
  WorkspaceMenu *self = data;
  gboolean       visible;

  self->change_id = 0;
  self->awaiting_count = FALSE;

  if (workspace_count (self) != self->want_count)
    {
      if (self->count_requests++ >= MAX_ATTEMPTS)
        {
          self->pending_index = -1;
          change_done (self);
          return G_SOURCE_REMOVE;
        }
      self->confirmed = FALSE;
      self->awaiting_count = TRUE;
      wnck_screen_change_workspace_count (self->screen, self->want_count);
      self->change_id = g_timeout_add (COUNT_WAIT_MS, change_step, self);
      return G_SOURCE_REMOVE;
    }

  if (uses_xfwm (self)
      && xfconf_channel_get_int (self->channel, PROP_COUNT, -1) != self->want_count)
    xfconf_channel_set_int (self->channel, PROP_COUNT, self->want_count);

  visible = names_visible (self);
  if (!visible || !names_saved (self))
    {
      if (self->name_writes >= MAX_ATTEMPTS)
        {
          change_done (self);
          return G_SOURCE_REMOVE;
        }
      /* saved twice and still not visible: no xfsettingsd, do its job */
      if (!visible && self->name_writes >= 2)
        self->publish_names = TRUE;
      self->name_writes++;
      self->confirmed = FALSE;
      write_names (self);
      self->change_id = g_timeout_add (SETTLE_MS, change_step, self);
      return G_SOURCE_REMOVE;
    }

  if (!self->confirmed)
    {
      self->confirmed = TRUE;
      self->change_id = g_timeout_add (SETTLE_MS, change_step, self);
      return G_SOURCE_REMOVE;
    }

  change_done (self);

  return G_SOURCE_REMOVE;
}

/* Takes ownership of @names. @delay_ms lets a first write of the names sink
 * in before the count starts changing. */
static void
change_start (WorkspaceMenu *self, gint count, gchar **names, guint delay_ms)
{
  change_finish (self);

  self->want_count = count;
  self->want_names = names;
  self->count_requests = 0;
  self->name_writes = 0;
  self->confirmed = FALSE;

  if (delay_ms > 0)
    self->change_id = g_timeout_add (delay_ms, change_step, self);
  else
    change_step (self);
}

/* TRUE while the window manager still has to add or remove a workspace. */
static gboolean
count_is_changing (WorkspaceMenu *self)
{
  return self->want_count >= 0 && workspace_count (self) != self->want_count;
}

/* ------------------------------------------------------------------------ */
/* Workspace actions                                                        */
/* ------------------------------------------------------------------------ */

static void
do_rename (WorkspaceMenu *self, gint index, const gchar *typed)
{
  gchar **names;

  if (index < 0 || index >= workspace_count (self) || count_is_changing (self))
    return;

  names = current_names (self);
  g_free (names[index]);
  names[index] = clean_name (typed, index);

  change_start (self, workspace_count (self), names, 0);
}

/* Adds a workspace at the end and switches to it as soon as it exists. */
static void
do_create (WorkspaceMenu *self, const gchar *typed)
{
  gint    n = workspace_count (self);
  gchar **names;

  if (count_is_changing (self))
    return;

  names = current_names (self);
  names[n] = clean_name (typed, n);

  self->pending_index = n;
  self->pending_time = gtk_get_current_event_time ();

  /* The name is saved before the workspace exists, so that xfsettingsd
   * finds it instead of inventing "Workspace N" and saving that. */
  change_start (self, n + 1, names, SEED_DELAY_MS);
  write_names (self);
}

/*
 * Window managers can only drop the last workspace, so to delete one in the
 * middle everything after it is shifted down by one first: windows and names.
 * The windows of the deleted workspace join its left neighbour (or its right
 * one when the first workspace is deleted).
 */
static void
do_delete (WorkspaceMenu *self, gint index)
{
  gint     n = workspace_count (self);
  gint     active = active_index (self);
  gint     target = index > 0 ? index - 1 : 0; /* in the new numbering */
  gint     new_active;
  guint32  time = gtk_get_current_event_time ();
  gchar  **names;
  GList   *l;
  gint     i;

  if (n <= 1 || index < 0 || index >= n || count_is_changing (self))
    return;

  for (l = wnck_screen_get_windows (self->screen); l != NULL; l = l->next)
    {
      WnckWorkspace *ws = wnck_window_get_workspace (l->data);
      WnckWorkspace *dest;
      gint           from, to;

      if (ws == NULL) /* shown on every workspace */
        continue;

      from = wnck_workspace_get_number (ws);
      if (from < index)
        continue;

      to = from == index ? target : from - 1;
      dest = wnck_screen_get_workspace (self->screen, to);
      if (to != from && dest != NULL)
        wnck_window_move_to_workspace (l->data, dest);
    }

  /* keep looking at the same workspace, whatever its new number is */
  if (active == index)
    new_active = target;
  else if (active > index)
    new_active = active - 1;
  else
    new_active = active;

  if (new_active != active)
    {
      self->keep_open_until = g_get_monotonic_time () + KEEP_OPEN_USEC;
      do_switch (self, new_active, time);
    }

  /* names move down with their workspace; one that was never given a name
   * ("Workspace 3") is renumbered so it doesn't end up in second place */
  names = current_names (self);
  g_free (names[index]);
  for (i = index; i < n - 1; i++)
    {
      gchar *unnamed = default_name (i + 1);

      names[i] = names[i + 1];
      if (g_strcmp0 (names[i], unnamed) == 0)
        {
          g_free (names[i]);
          names[i] = default_name (i);
        }
      g_free (unnamed);
    }
  names[n - 1] = NULL;

  change_start (self, n - 1, names, 0);
}

/* Where workspace @index ends up when @from is moved to @to. */
static gint
moved_index (gint index, gint from, gint to)
{
  if (index == from)
    return to;
  if (from < to && index > from && index <= to)
    return index - 1;
  if (from > to && index >= to && index < from)
    return index + 1;
  return index;
}

/*
 * Workspaces are just numbered slots, so "moving" one means giving every
 * affected slot the windows and the name of another, and following the
 * workspace you are looking at to its new number.
 */
static void
do_move (WorkspaceMenu *self, gint from, gint to)
{
  gint     n = workspace_count (self);
  gint     active = active_index (self);
  gint     new_active = moved_index (active, from, to);
  guint32  time = gtk_get_current_event_time ();
  gchar  **old_names, **names;
  GList   *l;
  gint     i;

  if (from == to || from < 0 || to < 0 || from >= n || to >= n
      || count_is_changing (self))
    return;

  for (l = wnck_screen_get_windows (self->screen); l != NULL; l = l->next)
    {
      WnckWorkspace *ws = wnck_window_get_workspace (l->data);
      WnckWorkspace *dest;
      gint           was, now;

      if (ws == NULL) /* shown on every workspace */
        continue;

      was = wnck_workspace_get_number (ws);
      now = moved_index (was, from, to);
      dest = wnck_screen_get_workspace (self->screen, now);
      if (now != was && dest != NULL)
        wnck_window_move_to_workspace (l->data, dest);
    }

  if (new_active != active)
    {
      self->keep_open_until = g_get_monotonic_time () + KEEP_OPEN_USEC;
      do_switch (self, new_active, time);
    }

  old_names = current_names (self);
  names = g_new0 (gchar *, n + 1);
  for (i = 0; i < n; i++)
    names[moved_index (i, from, to)] = old_names[i];
  g_free (old_names);

  change_start (self, n, names, 0);
}

/* ------------------------------------------------------------------------ */
/* Drop-down rows                                                           */
/* ------------------------------------------------------------------------ */

static Row *
row_data (GtkWidget *row)
{
  return g_object_get_data (G_OBJECT (row), "wsm-row");
}

static gboolean
row_is_plain (Row *r)
{
  return g_strcmp0 (gtk_stack_get_visible_child_name (GTK_STACK (r->stack)),
                    "view") == 0;
}

/* Puts every row (and the "new workspace" line) back to its normal look,
 * except @keep. Returns whether anything was being edited. */
static gboolean
reset_rows (WorkspaceMenu *self, Row *keep)
{
  GList    *rows = gtk_container_get_children (GTK_CONTAINER (self->list));
  GList    *l;
  gboolean  changed = FALSE;

  for (l = rows; l != NULL; l = l->next)
    {
      Row *r = row_data (l->data);

      if (r != NULL && r != keep && !row_is_plain (r))
        {
          gtk_stack_set_visible_child_name (GTK_STACK (r->stack), "view");
          gtk_widget_grab_focus (r->row);
          changed = TRUE;
        }
    }
  g_list_free (rows);

  if (g_strcmp0 (gtk_stack_get_visible_child_name (GTK_STACK (self->add_stack)),
                 "button") != 0)
    {
      gtk_stack_set_visible_child_name (GTK_STACK (self->add_stack), "button");
      gtk_widget_grab_focus (gtk_stack_get_visible_child (GTK_STACK (self->add_stack)));
      changed = TRUE;
    }

  return changed;
}

static void
row_start_rename (Row *r)
{
  reset_rows (r->self, r);
  gtk_entry_set_text (GTK_ENTRY (r->entry), shown_name (r->self, r->index));
  gtk_stack_set_visible_child_name (GTK_STACK (r->stack), "edit");
  gtk_widget_grab_focus (r->entry);
}

static void
row_commit_rename (Row *r)
{
  do_rename (r->self, r->index, gtk_entry_get_text (GTK_ENTRY (r->entry)));
  gtk_stack_set_visible_child_name (GTK_STACK (r->stack), "view");
  gtk_widget_grab_focus (r->row);
}

static void
row_delete_now (Row *r)
{
  /* the row is stale until the window manager has caught up */
  gtk_widget_set_sensitive (r->row, FALSE);
  do_delete (r->self, r->index);
}

/* Empty workspaces go at once; otherwise say where the windows will end up. */
static void
row_start_delete (Row *r)
{
  WorkspaceMenu *self = r->self;
  gint           windows;
  gchar         *name, *neighbour;
  gchar         *text;

  if (workspace_count (self) <= 1)
    return;

  windows = count_windows (self, r->index);
  if (windows == 0)
    {
      row_delete_now (r);
      return;
    }

  name = shorten (shown_name (self, r->index), CONFIRM_MAX_CHARS);
  neighbour = shorten (shown_name (self, r->index > 0 ? r->index - 1 : 1),
                       CONFIRM_MAX_CHARS);
  if (windows == 1)
    text = g_strdup_printf ("Delete “%s”? Its window moves to “%s”.", name, neighbour);
  else
    text = g_strdup_printf ("Delete “%s”? Its %d windows move to “%s”.",
                            name, windows, neighbour);
  g_free (neighbour);
  g_free (name);

  reset_rows (self, r);
  gtk_label_set_text (GTK_LABEL (r->confirm_label), text);
  gtk_stack_set_visible_child_name (GTK_STACK (r->stack), "confirm");
  gtk_widget_grab_focus (r->confirm_button);
  g_free (text);
}

static void
row_cancel (Row *r)
{
  gtk_stack_set_visible_child_name (GTK_STACK (r->stack), "view");
  gtk_widget_grab_focus (r->row);
}

static void
on_rename_clicked (GtkButton *button, Row *r)
{
  row_start_rename (r);
}

static void
on_delete_clicked (GtkButton *button, Row *r)
{
  row_start_delete (r);
}

static void
on_confirm_clicked (GtkButton *button, Row *r)
{
  row_delete_now (r);
}

static void
on_cancel_clicked (GtkButton *button, Row *r)
{
  row_cancel (r);
}

static void
on_rename_activate (GtkEntry *entry, Row *r)
{
  row_commit_rename (r);
}

static void
on_rename_icon (GtkEntry *entry, GtkEntryIconPosition pos, GdkEvent *event, Row *r)
{
  row_commit_rename (r);
}

static GtkWidget *
icon_button (const gchar *icon, const gchar *tooltip)
{
  GtkWidget *button = gtk_button_new_from_icon_name (icon, GTK_ICON_SIZE_MENU);

  gtk_button_set_relief (GTK_BUTTON (button), GTK_RELIEF_NONE);
  gtk_widget_set_tooltip_text (button, tooltip);
  gtk_widget_set_valign (button, GTK_ALIGN_CENTER);
  gtk_style_context_add_class (gtk_widget_get_style_context (button), "wsm-icon");

  return button;
}

static GtkWidget *
row_new (WorkspaceMenu *self, gint index, gboolean is_active, gboolean can_delete)
{
  Row       *r = g_new0 (Row, 1);
  GtkWidget *box, *check, *name, *button;
  gchar     *text;
  gint       windows = count_windows (self, index);

  r->self = self;
  r->index = index;
  r->position = index;
  r->row = gtk_list_box_row_new ();
  g_object_set_data_full (G_OBJECT (r->row), "wsm-row", r, g_free);
  gtk_widget_set_tooltip_text (r->row, "Click to go there, drag to reorder");
  /* dragging needs to hear the pointer move while the button is down */
  gtk_widget_add_events (r->row, GDK_BUTTON_PRESS_MASK | GDK_BUTTON_RELEASE_MASK
                                 | GDK_BUTTON1_MOTION_MASK);

  r->stack = gtk_stack_new ();
  gtk_stack_set_hhomogeneous (GTK_STACK (r->stack), FALSE);
  gtk_container_add (GTK_CONTAINER (r->row), r->stack);

  /* normal look: [check] name ... windows [rename] [delete] */
  box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
  gtk_style_context_add_class (gtk_widget_get_style_context (box), "wsm-row");
  gtk_stack_add_named (GTK_STACK (r->stack), box, "view");

  check = gtk_image_new_from_icon_name ("object-select-symbolic", GTK_ICON_SIZE_MENU);
  gtk_widget_set_opacity (check, is_active ? 1.0 : 0.0);
  gtk_box_pack_start (GTK_BOX (box), check, FALSE, FALSE, 0);

  text = shorten (shown_name (self, index), ROW_MAX_CHARS);
  name = gtk_label_new (text);
  gtk_label_set_xalign (GTK_LABEL (name), 0.0);
  if (g_strcmp0 (text, shown_name (self, index)) != 0)
    gtk_widget_set_tooltip_text (name, shown_name (self, index));
  g_free (text);
  if (is_active)
    gtk_style_context_add_class (gtk_widget_get_style_context (name), "wsm-active");
  gtk_box_pack_start (GTK_BOX (box), name, TRUE, TRUE, 0);

  if (windows > 0)
    {
      gchar     *tip = g_strdup_printf (windows == 1 ? "%d window" : "%d windows", windows);
      GtkWidget *count;

      text = g_strdup_printf ("%d", windows);
      count = gtk_label_new (text);

      gtk_style_context_add_class (gtk_widget_get_style_context (count), "dim-label");
      gtk_widget_set_tooltip_text (count, tip);
      gtk_box_pack_start (GTK_BOX (box), count, FALSE, FALSE, 4);
      g_free (text);
      g_free (tip);
    }

  button = icon_button ("document-edit-symbolic", "Rename (F2)");
  g_signal_connect (button, "clicked", G_CALLBACK (on_rename_clicked), r);
  gtk_box_pack_start (GTK_BOX (box), button, FALSE, FALSE, 0);

  button = icon_button ("edit-delete-symbolic",
                        can_delete ? "Delete (Del)" : "The last workspace can't be deleted");
  gtk_widget_set_sensitive (button, can_delete);
  g_signal_connect (button, "clicked", G_CALLBACK (on_delete_clicked), r);
  gtk_box_pack_start (GTK_BOX (box), button, FALSE, FALSE, 0);

  /* renaming */
  box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
  gtk_style_context_add_class (gtk_widget_get_style_context (box), "wsm-row");
  gtk_stack_add_named (GTK_STACK (r->stack), box, "edit");

  r->entry = gtk_entry_new ();
  gtk_entry_set_icon_from_icon_name (GTK_ENTRY (r->entry), GTK_ENTRY_ICON_SECONDARY,
                                     "object-select-symbolic");
  gtk_entry_set_icon_tooltip_text (GTK_ENTRY (r->entry), GTK_ENTRY_ICON_SECONDARY,
                                   "Save name (Enter)");
  g_signal_connect (r->entry, "activate", G_CALLBACK (on_rename_activate), r);
  g_signal_connect (r->entry, "icon-press", G_CALLBACK (on_rename_icon), r);
  gtk_box_pack_start (GTK_BOX (box), r->entry, TRUE, TRUE, 0);

  /* asking before a workspace with windows is deleted */
  box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
  gtk_style_context_add_class (gtk_widget_get_style_context (box), "wsm-row");
  gtk_stack_add_named (GTK_STACK (r->stack), box, "confirm");

  r->confirm_label = gtk_label_new (NULL);
  gtk_label_set_xalign (GTK_LABEL (r->confirm_label), 0.0);
  gtk_box_pack_start (GTK_BOX (box), r->confirm_label, TRUE, TRUE, 0);

  button = gtk_button_new_with_label ("Cancel");
  gtk_widget_set_valign (button, GTK_ALIGN_CENTER);
  g_signal_connect (button, "clicked", G_CALLBACK (on_cancel_clicked), r);
  gtk_box_pack_start (GTK_BOX (box), button, FALSE, FALSE, 0);

  r->confirm_button = gtk_button_new_with_label ("Delete");
  gtk_widget_set_valign (r->confirm_button, GTK_ALIGN_CENTER);
  gtk_style_context_add_class (gtk_widget_get_style_context (r->confirm_button),
                               "destructive-action");
  g_signal_connect (r->confirm_button, "clicked", G_CALLBACK (on_confirm_clicked), r);
  gtk_box_pack_start (GTK_BOX (box), r->confirm_button, FALSE, FALSE, 0);

  return r->row;
}

/* ------------------------------------------------------------------------ */
/* Drop-down window                                                         */
/* ------------------------------------------------------------------------ */

static Row *
focused_row (WorkspaceMenu *self)
{
  GtkWidget *focus = gtk_window_get_focus (GTK_WINDOW (self->popup));
  GtkWidget *row;

  if (focus == NULL)
    return NULL;

  row = gtk_widget_get_ancestor (focus, GTK_TYPE_LIST_BOX_ROW);

  return row != NULL ? row_data (row) : NULL;
}

static void
focus_row_at (WorkspaceMenu *self, gint index)
{
  GtkListBoxRow *row;

  row = gtk_list_box_get_row_at_index (GTK_LIST_BOX (self->list), MAX (index, 0));
  if (row != NULL)
    gtk_widget_grab_focus (GTK_WIDGET (row));
}

static void
popup_rebuild (WorkspaceMenu *self)
{
  Row      *focused = focused_row (self);
  gint      keep = focused != NULL ? focused->index : -1;
  gboolean  in_list = focused != NULL || !gtk_widget_get_visible (self->popup);
  gint      n = workspace_count (self);
  gint      active = active_index (self);
  gint      i;

  if (self->focus_after >= 0)
    {
      keep = self->focus_after;
      in_list = TRUE;
      self->focus_after = -1;
    }

  /* the rows are about to go, and with them whatever was being dragged */
  self->drag_row = NULL;
  self->dragging = FALSE;

  gtk_container_foreach (GTK_CONTAINER (self->list),
                         (GtkCallback) (void (*) (void)) gtk_widget_destroy, NULL);

  for (i = 0; i < n; i++)
    gtk_list_box_insert (GTK_LIST_BOX (self->list),
                         row_new (self, i, i == active, n > 1), -1);
  gtk_widget_show_all (self->list);

  /* leave the keyboard where it was, unless it is typing a new name below */
  if (in_list)
    focus_row_at (self, keep >= 0 ? MIN (keep, n - 1) : active);
}

static void
popup_place (WorkspaceMenu *self)
{
  gint x = 0, y = 0;

  if (self->position_func != NULL)
    {
      self->position_func (self->popup, self->button, &x, &y, self->position_data);
    }
  else
    {
      GdkWindow     *window = gtk_widget_get_window (self->button);
      GtkAllocation  alloc;

      if (window == NULL)
        return;
      gdk_window_get_origin (window, &x, &y);
      gtk_widget_get_allocation (self->button, &alloc);
      x += alloc.x;
      y += alloc.y + alloc.height;
    }

  gtk_window_move (GTK_WINDOW (self->popup), x, y);
}

static void
popup_show (WorkspaceMenu *self)
{
  gtk_stack_set_visible_child_name (GTK_STACK (self->add_stack), "button");
  popup_rebuild (self);
  popup_place (self);
  gtk_window_present_with_time (GTK_WINDOW (self->popup),
                                gtk_get_current_event_time ());
  focus_row_at (self, active_index (self));
}

static void
on_button_toggled (GtkToggleButton *button, WorkspaceMenu *self)
{
  if (!gtk_toggle_button_get_active (button))
    {
      popup_hide (self);
    }
  else if (g_get_monotonic_time () - self->hidden_at < REOPEN_GUARD_USEC)
    {
      g_signal_handlers_block_by_func (button, on_button_toggled, self);
      gtk_toggle_button_set_active (button, FALSE);
      g_signal_handlers_unblock_by_func (button, on_button_toggled, self);
    }
  else
    {
      popup_show (self);
    }
}

static void
popup_hide (WorkspaceMenu *self)
{
  if (!gtk_widget_get_visible (self->popup))
    return;

  gtk_widget_hide (self->popup);
  self->hidden_at = g_get_monotonic_time ();
  self->keep_open_until = 0;
  self->drag_row = NULL;
  self->dragging = FALSE;

  g_signal_handlers_block_by_func (self->button, on_button_toggled, self);
  gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (self->button), FALSE);
  g_signal_handlers_unblock_by_func (self->button, on_button_toggled, self);
}

/*
 * Losing the keyboard closes the drop-down - but not on the spot. Moving or
 * deleting the workspace you are on makes the window manager switch
 * workspaces, and it gives the keyboard to a window there. That is our own
 * doing, so in that case the drop-down asks for the keyboard back instead.
 */
static gboolean
focus_check (gpointer data)
{
  WorkspaceMenu *self = data;

  self->focus_check_id = 0;

  if (!gtk_widget_get_visible (self->popup)
      || gtk_window_is_active (GTK_WINDOW (self->popup)))
    return G_SOURCE_REMOVE;

  if (g_get_monotonic_time () < self->keep_open_until)
    {
      GdkWindow *window = gtk_widget_get_window (self->popup);

      self->keep_open_until = 0;
      gtk_window_present_with_time (GTK_WINDOW (self->popup),
                                    gdk_x11_get_server_time (window));
      self->focus_check_id = g_timeout_add (4 * FOCUS_CHECK_MS, focus_check, self);
    }
  else
    {
      popup_hide (self);
    }

  return G_SOURCE_REMOVE;
}

static gboolean
on_popup_focus_out (GtkWidget *popup, GdkEventFocus *event, WorkspaceMenu *self)
{
  if (self->focus_check_id == 0)
    self->focus_check_id = g_timeout_add (FOCUS_CHECK_MS, focus_check, self);
  return FALSE;
}

/* The drop-down grows and shrinks; keep it attached to the panel. */
static void
on_popup_size_allocate (GtkWidget *popup, GtkAllocation *alloc, WorkspaceMenu *self)
{
  if (gtk_widget_get_visible (popup))
    popup_place (self);
}

static void
add_start (WorkspaceMenu *self)
{
  gchar *suggestion = default_name (workspace_count (self));

  /* start from a usable name, selected so that typing replaces it */
  reset_rows (self, NULL);
  gtk_entry_set_text (GTK_ENTRY (self->add_entry), suggestion);
  gtk_stack_set_visible_child_name (GTK_STACK (self->add_stack), "entry");
  gtk_widget_grab_focus (self->add_entry);
  g_free (suggestion);
}

static void
add_commit (WorkspaceMenu *self)
{
  do_create (self, gtk_entry_get_text (GTK_ENTRY (self->add_entry)));
  popup_hide (self);
}

/* ------------------------------------------------------------------------ */
/* Dragging rows                                                            */
/* ------------------------------------------------------------------------ */

/* Rows are shown by position, so a dragged row moves without being taken
 * out of the list (which would break the drag). */
static gint
sort_rows (GtkListBoxRow *a, GtkListBoxRow *b, gpointer data)
{
  Row *ra = row_data (GTK_WIDGET (a));
  Row *rb = row_data (GTK_WIDGET (b));

  return (ra != NULL ? ra->position : 0) - (rb != NULL ? rb->position : 0);
}

static void
drag_set_look (WorkspaceMenu *self, Row *r, gboolean dragging)
{
  GtkStyleContext *context = gtk_widget_get_style_context (r->row);
  GdkWindow       *window = gtk_widget_get_window (self->popup);
  GdkCursor       *cursor = NULL;

  if (dragging)
    {
      gtk_style_context_add_class (context, "wsm-dragging");
      cursor = gdk_cursor_new_from_name (gtk_widget_get_display (self->popup), "grabbing");
    }
  else
    {
      gtk_style_context_remove_class (context, "wsm-dragging");
    }

  if (window != NULL)
    gdk_window_set_cursor (window, cursor);
  g_clear_object (&cursor);
}

/* Forgets the drag and puts the rows back where they belong. */
static void
drag_abort (WorkspaceMenu *self)
{
  if (self->drag_row != NULL && self->dragging)
    drag_set_look (self, self->drag_row, FALSE);

  self->drag_row = NULL;
  if (self->dragging)
    {
      self->dragging = FALSE;
      self->dropped_at = g_get_monotonic_time ();
      queue_refresh (self);
    }
}

static void
on_drag_begin (GtkGestureDrag *drag, gdouble x, gdouble y, WorkspaceMenu *self)
{
  GtkListBoxRow  *row = gtk_list_box_get_row_at_y (GTK_LIST_BOX (self->list), (gint) y);
  Row            *r = row != NULL ? row_data (GTK_WIDGET (row)) : NULL;
  const GdkEvent *event = gtk_gesture_get_last_event (GTK_GESTURE (drag), NULL);
  GtkWidget      *pressed = event != NULL ? gtk_get_event_widget ((GdkEvent *) event) : NULL;

  self->drag_row = NULL;
  self->dragging = FALSE;

  /* not from a button, not while a row is being renamed or deleted */
  if (r == NULL || !row_is_plain (r)
      || workspace_count (self) < 2 || count_is_changing (self)
      || (pressed != NULL && gtk_widget_get_ancestor (pressed, GTK_TYPE_BUTTON) != NULL))
    {
      gtk_gesture_set_state (GTK_GESTURE (drag), GTK_EVENT_SEQUENCE_DENIED);
      return;
    }

  self->drag_row = r;
  self->drag_y = y;
}

static void
on_drag_update (GtkGestureDrag *drag, gdouble dx, gdouble dy, WorkspaceMenu *self)
{
  Row           *r = self->drag_row;
  GtkListBoxRow *under;
  Row           *other;
  GList         *rows, *l;
  gint           from, to, height;

  if (r == NULL)
    return;

  if (!self->dragging)
    {
      /* a click that wobbles a little is still a click */
      if (!gtk_drag_check_threshold (self->list, 0, 0, (gint) dx, (gint) dy))
        return;

      self->dragging = TRUE;
      gtk_gesture_set_state (GTK_GESTURE (drag), GTK_EVENT_SEQUENCE_CLAIMED);
      drag_set_look (self, r, TRUE);
    }

  /* the row follows the pointer: it takes the place of the row under it */
  height = gtk_widget_get_allocated_height (self->list);
  under = gtk_list_box_get_row_at_y (GTK_LIST_BOX (self->list),
                                     (gint) CLAMP (self->drag_y + dy, 0, height - 1));
  other = under != NULL ? row_data (GTK_WIDGET (under)) : NULL;
  if (other == NULL || other == r)
    return;

  from = r->position;
  to = other->position;
  rows = gtk_container_get_children (GTK_CONTAINER (self->list));
  for (l = rows; l != NULL; l = l->next)
    {
      Row *each = row_data (l->data);

      if (each != NULL)
        each->position = moved_index (each->position, from, to);
    }
  g_list_free (rows);

  gtk_list_box_invalidate_sort (GTK_LIST_BOX (self->list));
}

static void
on_drag_end (GtkGestureDrag *drag, gdouble dx, gdouble dy, WorkspaceMenu *self)
{
  Row *r = self->drag_row;

  if (r == NULL || !self->dragging)
    {
      self->drag_row = NULL;
      return;
    }

  drag_set_look (self, r, FALSE);
  self->drag_row = NULL;
  self->dragging = FALSE;
  self->dropped_at = g_get_monotonic_time ();

  self->focus_after = r->position;
  do_move (self, r->index, r->position);
  queue_refresh (self);
}

static void
on_drag_cancel (GtkGesture *drag, GdkEventSequence *sequence, WorkspaceMenu *self)
{
  drag_abort (self);
}

/* Keyboard version of dragging: the row trades places with its neighbour. */
static void
row_move_by (Row *r, gint step)
{
  WorkspaceMenu *self = r->self;
  gint           to = r->index + step;

  if (to < 0 || to >= workspace_count (self) || count_is_changing (self))
    return;

  self->focus_after = to;
  do_move (self, r->index, to);
  queue_refresh (self);
}

static gboolean
on_popup_key_press (GtkWidget *popup, GdkEventKey *event, WorkspaceMenu *self)
{
  GtkWidget *focus = gtk_window_get_focus (GTK_WINDOW (popup));
  Row       *r;

  if (event->keyval == GDK_KEY_Escape)
    {
      if (self->dragging)
        drag_abort (self);
      else if (!reset_rows (self, NULL))
        popup_hide (self);
      return TRUE;
    }

  /* everything else belongs to the name being typed */
  if (focus != NULL && GTK_IS_ENTRY (focus))
    return FALSE;

  if (event->keyval == GDK_KEY_Insert || event->keyval == GDK_KEY_plus
      || event->keyval == GDK_KEY_KP_Add)
    {
      add_start (self);
      return TRUE;
    }

  r = focused_row (self);
  if (r != NULL && row_is_plain (r))
    {
      if ((event->state & (GDK_CONTROL_MASK | GDK_MOD1_MASK)) != 0
          && (event->keyval == GDK_KEY_Up || event->keyval == GDK_KEY_Down))
        {
          row_move_by (r, event->keyval == GDK_KEY_Up ? -1 : 1);
          return TRUE;
        }
      if (event->keyval == GDK_KEY_F2)
        {
          row_start_rename (r);
          return TRUE;
        }
      if (event->keyval == GDK_KEY_Delete || event->keyval == GDK_KEY_KP_Delete)
        {
          row_start_delete (r);
          return TRUE;
        }
    }

  return FALSE;
}

static void
on_row_activated (GtkListBox *list, GtkListBoxRow *row, WorkspaceMenu *self)
{
  Row *r = row_data (GTK_WIDGET (row));

  /* letting go of a dragged row is not a click on it */
  if (r == NULL || !row_is_plain (r) || self->dragging
      || g_get_monotonic_time () - self->dropped_at < REOPEN_GUARD_USEC)
    return;

  do_switch (self, r->index, gtk_get_current_event_time ());
  popup_hide (self);
}

static void
on_add_clicked (GtkButton *button, WorkspaceMenu *self)
{
  add_start (self);
}

static void
on_add_activate (GtkEntry *entry, WorkspaceMenu *self)
{
  add_commit (self);
}

static void
on_add_icon (GtkEntry *entry, GtkEntryIconPosition pos, GdkEvent *event, WorkspaceMenu *self)
{
  add_commit (self);
}

static void
popup_build (WorkspaceMenu *self)
{
  static const gchar css[] =
    ".wsm-popup { border: 1px solid alpha(currentColor, 0.3); }"
    ".wsm-popup list { background: none; }"
    ".wsm-row { padding: 3px 6px; min-height: 30px; }"
    ".wsm-active { font-weight: bold; }"
    ".wsm-dragging { background-color: alpha(currentColor, 0.16); }"
    ".wsm-icon { padding: 3px; min-width: 22px; min-height: 22px; }"
    ".wsm-add { padding: 4px 6px; }";
  GtkCssProvider *provider;
  GtkWidget      *frame, *box, *button, *content, *image, *label;

  provider = gtk_css_provider_new ();
  gtk_css_provider_load_from_data (provider, css, -1, NULL);
  gtk_style_context_add_provider_for_screen (gdk_screen_get_default (),
                                             GTK_STYLE_PROVIDER (provider),
                                             GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
  g_object_unref (provider);

  self->popup = gtk_window_new (GTK_WINDOW_TOPLEVEL);
  gtk_window_set_title (GTK_WINDOW (self->popup), "Workspaces");
  gtk_window_set_decorated (GTK_WINDOW (self->popup), FALSE);
  gtk_window_set_resizable (GTK_WINDOW (self->popup), FALSE);
  gtk_window_set_skip_taskbar_hint (GTK_WINDOW (self->popup), TRUE);
  gtk_window_set_skip_pager_hint (GTK_WINDOW (self->popup), TRUE);
  gtk_window_set_keep_above (GTK_WINDOW (self->popup), TRUE);
  gtk_window_set_type_hint (GTK_WINDOW (self->popup), GDK_WINDOW_TYPE_HINT_UTILITY);
  gtk_window_stick (GTK_WINDOW (self->popup));
  g_signal_connect (self->popup, "focus-out-event", G_CALLBACK (on_popup_focus_out), self);
  g_signal_connect (self->popup, "key-press-event", G_CALLBACK (on_popup_key_press), self);
  g_signal_connect (self->popup, "size-allocate", G_CALLBACK (on_popup_size_allocate), self);
  g_signal_connect (self->popup, "delete-event", G_CALLBACK (gtk_widget_hide_on_delete), NULL);

  frame = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  gtk_style_context_add_class (gtk_widget_get_style_context (frame), "wsm-popup");
  gtk_container_add (GTK_CONTAINER (self->popup), frame);

  self->list = gtk_list_box_new ();
  gtk_list_box_set_selection_mode (GTK_LIST_BOX (self->list), GTK_SELECTION_NONE);
  gtk_widget_set_size_request (self->list, 260, -1);
  gtk_list_box_set_sort_func (GTK_LIST_BOX (self->list), sort_rows, NULL, NULL);
  g_signal_connect (self->list, "row-activated", G_CALLBACK (on_row_activated), self);

  /* watches presses anywhere in the list, before the rows get them */
  self->drag = gtk_gesture_drag_new (self->list);
  gtk_event_controller_set_propagation_phase (GTK_EVENT_CONTROLLER (self->drag),
                                              GTK_PHASE_CAPTURE);
  g_signal_connect (self->drag, "drag-begin", G_CALLBACK (on_drag_begin), self);
  g_signal_connect (self->drag, "drag-update", G_CALLBACK (on_drag_update), self);
  g_signal_connect (self->drag, "drag-end", G_CALLBACK (on_drag_end), self);
  g_signal_connect (self->drag, "cancel", G_CALLBACK (on_drag_cancel), self);
  gtk_box_pack_start (GTK_BOX (frame), self->list, FALSE, FALSE, 0);

  gtk_box_pack_start (GTK_BOX (frame),
                      gtk_separator_new (GTK_ORIENTATION_HORIZONTAL), FALSE, FALSE, 0);

  /* last line: a button that turns into a text field */
  self->add_stack = gtk_stack_new ();
  gtk_box_pack_start (GTK_BOX (frame), self->add_stack, FALSE, FALSE, 0);

  button = gtk_button_new ();
  gtk_button_set_relief (GTK_BUTTON (button), GTK_RELIEF_NONE);
  gtk_widget_set_tooltip_text (button, "Add a workspace (Ins)");
  content = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
  gtk_style_context_add_class (gtk_widget_get_style_context (content), "wsm-add");
  image = gtk_image_new_from_icon_name ("list-add-symbolic", GTK_ICON_SIZE_MENU);
  label = gtk_label_new ("New workspace");
  gtk_box_pack_start (GTK_BOX (content), image, FALSE, FALSE, 0);
  gtk_box_pack_start (GTK_BOX (content), label, FALSE, FALSE, 0);
  gtk_container_add (GTK_CONTAINER (button), content);
  g_signal_connect (button, "clicked", G_CALLBACK (on_add_clicked), self);
  gtk_stack_add_named (GTK_STACK (self->add_stack), button, "button");

  box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_style_context_add_class (gtk_widget_get_style_context (box), "wsm-add");
  self->add_entry = gtk_entry_new ();
  gtk_entry_set_icon_from_icon_name (GTK_ENTRY (self->add_entry), GTK_ENTRY_ICON_SECONDARY,
                                     "object-select-symbolic");
  gtk_entry_set_icon_tooltip_text (GTK_ENTRY (self->add_entry), GTK_ENTRY_ICON_SECONDARY,
                                   "Create and go there (Enter)");
  g_signal_connect (self->add_entry, "activate", G_CALLBACK (on_add_activate), self);
  g_signal_connect (self->add_entry, "icon-press", G_CALLBACK (on_add_icon), self);
  gtk_box_pack_start (GTK_BOX (box), self->add_entry, TRUE, TRUE, 0);
  gtk_stack_add_named (GTK_STACK (self->add_stack), box, "entry");

  gtk_widget_show_all (frame);
}

/* ------------------------------------------------------------------------ */
/* Panel button                                                             */
/* ------------------------------------------------------------------------ */

static void
button_update (WorkspaceMenu *self)
{
  gint         active = active_index (self);
  const gchar *name;
  gchar       *text, *tip;

  if (active < 0)
    {
      gtk_label_set_text (GTK_LABEL (self->label), "—");
      gtk_widget_set_tooltip_text (self->button, NULL);
      return;
    }

  name = shown_name (self, active);
  text = shorten (name, BUTTON_MAX_CHARS);
  gtk_label_set_text (GTK_LABEL (self->label), text);
  g_free (text);

  tip = g_strdup_printf ("%s — workspace %d of %d", name, active + 1, workspace_count (self));
  gtk_widget_set_tooltip_text (self->button, tip);
  g_free (tip);
}

static gboolean
on_button_scroll (GtkWidget *button, GdkEventScroll *event, WorkspaceMenu *self)
{
  gint step;

  switch (event->direction)
    {
    case GDK_SCROLL_UP:
    case GDK_SCROLL_LEFT:
      step = -1;
      break;
    case GDK_SCROLL_DOWN:
    case GDK_SCROLL_RIGHT:
      step = 1;
      break;
    default:
      return FALSE;
    }

  do_switch (self, active_index (self) + step, event->time);

  return TRUE;
}

/* ------------------------------------------------------------------------ */
/* Following the window manager                                             */
/* ------------------------------------------------------------------------ */

static void
on_name_changed (WnckWorkspace *ws, WorkspaceMenu *self)
{
  queue_refresh (self);
}

static gboolean
refresh (gpointer data)
{
  WorkspaceMenu *self = data;
  gint           n = workspace_count (self);
  gint           i;

  self->refresh_id = 0;

  for (i = 0; i < n; i++)
    {
      WnckWorkspace *ws = wnck_screen_get_workspace (self->screen, i);

      if (ws != NULL
          && g_signal_handler_find (ws, G_SIGNAL_MATCH_FUNC | G_SIGNAL_MATCH_DATA,
                                    0, 0, NULL, on_name_changed, self) == 0)
        g_signal_connect (ws, "name-changed", G_CALLBACK (on_name_changed), self);
    }

  button_update (self);
  if (gtk_widget_get_visible (self->popup) && !self->dragging)
    popup_rebuild (self);

  /* the window manager delivered the workspace count a change waits for */
  if (self->awaiting_count && self->want_count == n)
    {
      g_source_remove (self->change_id);
      change_step (self);
    }

  return G_SOURCE_REMOVE;
}

/* Several changes usually arrive together; redraw once they have all landed. */
static void
queue_refresh (WorkspaceMenu *self)
{
  if (self->refresh_id == 0)
    self->refresh_id = g_idle_add (refresh, self);
}

static void
on_active_workspace_changed (WnckScreen *screen, WnckWorkspace *previous, WorkspaceMenu *self)
{
  queue_refresh (self);
}

static void
on_workspace_created (WnckScreen *screen, WnckWorkspace *ws, WorkspaceMenu *self)
{
  if (self->pending_index >= 0 && wnck_workspace_get_number (ws) == self->pending_index)
    {
      wnck_workspace_activate (ws, self->pending_time);
      self->pending_index = -1;
    }

  queue_refresh (self);
}

static void
on_workspace_destroyed (WnckScreen *screen, WnckWorkspace *ws, WorkspaceMenu *self)
{
  queue_refresh (self);
}

/* ------------------------------------------------------------------------ */
/* Public                                                                   */
/* ------------------------------------------------------------------------ */

WorkspaceMenu *
workspace_menu_new (GtkWidget *toggle_button)
{
  WorkspaceMenu *self = g_new0 (WorkspaceMenu, 1);
  GError        *error = NULL;

  g_return_val_if_fail (GTK_IS_TOGGLE_BUTTON (toggle_button), NULL);

  self->pending_index = -1;
  self->want_count = -1;
  self->focus_after = -1;

  /* Without xfconf everything still works, the changes just aren't saved. */
  if (xfconf_init (&error))
    {
      self->channel = xfconf_channel_get (XFWM_CHANNEL);
    }
  else
    {
      g_warning ("workspace-menu: xfconf is unavailable: %s", error->message);
      g_clear_error (&error);
    }

  /* lets the window manager treat our requests like a pager's */
  wnck_set_client_type (WNCK_CLIENT_TYPE_PAGER);
  self->screen = wnck_screen_get_default ();
  g_signal_connect (self->screen, "active-workspace-changed",
                    G_CALLBACK (on_active_workspace_changed), self);
  g_signal_connect (self->screen, "workspace-created",
                    G_CALLBACK (on_workspace_created), self);
  g_signal_connect (self->screen, "workspace-destroyed",
                    G_CALLBACK (on_workspace_destroyed), self);

  self->button = toggle_button;
  self->label = gtk_label_new (NULL);
  gtk_widget_set_margin_start (self->label, 4);
  gtk_widget_set_margin_end (self->label, 4);
  gtk_container_add (GTK_CONTAINER (self->button), self->label);
  gtk_widget_show (self->label);
  gtk_widget_add_events (self->button, GDK_SCROLL_MASK);
  g_signal_connect (self->button, "toggled", G_CALLBACK (on_button_toggled), self);
  g_signal_connect (self->button, "scroll-event", G_CALLBACK (on_button_scroll), self);

  popup_build (self);
  workspace_menu_set_vertical (self, FALSE);

  wnck_screen_force_update (self->screen);
  refresh (self);

  return self;
}

void
workspace_menu_free (WorkspaceMenu *self)
{
  gint i;

  if (self == NULL)
    return;

  if (self->refresh_id != 0)
    g_source_remove (self->refresh_id);
  if (self->focus_check_id != 0)
    g_source_remove (self->focus_check_id);
  change_finish (self);

  g_signal_handlers_disconnect_by_data (self->screen, self);
  for (i = 0; i < workspace_count (self); i++)
    g_signal_handlers_disconnect_by_data (wnck_screen_get_workspace (self->screen, i), self);
  g_signal_handlers_disconnect_by_data (self->button, self);

  gtk_widget_destroy (self->popup);
  g_clear_object (&self->drag);
  if (self->channel != NULL)
    xfconf_shutdown ();
  g_free (self);
}

GtkWidget *
workspace_menu_get_popup (WorkspaceMenu *self)
{
  return self->popup;
}

void
workspace_menu_set_position_func (WorkspaceMenu             *self,
                                  WorkspaceMenuPositionFunc  func,
                                  gpointer                   user_data)
{
  self->position_func = func;
  self->position_data = user_data;
}

void
workspace_menu_set_vertical (WorkspaceMenu *self, gboolean vertical)
{
  gtk_label_set_angle (GTK_LABEL (self->label), vertical ? 270 : 0);
}
