/*
 * Workspace Menu - the panel-independent part: a toggle button showing the
 * current workspace name, and the drop-down used to switch, add, rename and
 * delete workspaces.
 */
#ifndef WORKSPACE_MENU_H
#define WORKSPACE_MENU_H

#include <gtk/gtk.h>

G_BEGIN_DECLS

typedef struct _WorkspaceMenu WorkspaceMenu;

/* Decides where the drop-down goes on screen (root coordinates). */
typedef void (*WorkspaceMenuPositionFunc) (GtkWidget *popup,
                                           GtkWidget *button,
                                           gint      *x,
                                           gint      *y,
                                           gpointer   user_data);

/* Takes an empty GtkToggleButton and fills it with the workspace name. */
WorkspaceMenu *workspace_menu_new               (GtkWidget *toggle_button);
void           workspace_menu_free              (WorkspaceMenu *self);

GtkWidget     *workspace_menu_get_popup         (WorkspaceMenu *self);
void           workspace_menu_set_position_func (WorkspaceMenu *self,
                                                 WorkspaceMenuPositionFunc func,
                                                 gpointer user_data);
/* Rotates the name for vertical panels. */
void           workspace_menu_set_vertical      (WorkspaceMenu *self,
                                                 gboolean vertical);

G_END_DECLS

#endif
