/*
 * Workspace Menu - the glue that puts the button into the Xfce panel.
 */
#include <libxfce4panel/libxfce4panel.h>

#include "workspace-menu.h"

static void
position_popup (GtkWidget *popup, GtkWidget *button, gint *x, gint *y, gpointer data)
{
  xfce_panel_plugin_position_widget (XFCE_PANEL_PLUGIN (data), popup, button, x, y);
}

/* An auto-hiding panel must stay put while the drop-down hangs off it. */
static void
popup_shown (GtkWidget *popup, XfcePanelPlugin *plugin)
{
  xfce_panel_plugin_block_autohide (plugin, TRUE);
}

static void
popup_hidden (GtkWidget *popup, XfcePanelPlugin *plugin)
{
  xfce_panel_plugin_block_autohide (plugin, FALSE);
}

/* The default would make the plugin a square; it is as wide as the name. */
static gboolean
size_changed (XfcePanelPlugin *plugin, gint size, gpointer data)
{
  gtk_widget_set_size_request (GTK_WIDGET (plugin), -1, -1);
  return TRUE;
}

static void
mode_changed (XfcePanelPlugin *plugin, XfcePanelPluginMode mode, WorkspaceMenu *menu)
{
  workspace_menu_set_vertical (menu, mode == XFCE_PANEL_PLUGIN_MODE_VERTICAL);
}

static void
open_settings (GtkMenuItem *item, XfcePanelPlugin *plugin)
{
  GError *error = NULL;

  if (!g_spawn_command_line_async ("xfwm4-workspace-settings", &error))
    {
      g_warning ("workspace-menu: %s", error->message);
      g_error_free (error);
    }
}

static void
free_data (XfcePanelPlugin *plugin, WorkspaceMenu *menu)
{
  workspace_menu_free (menu);
}

static void
construct (XfcePanelPlugin *plugin)
{
  GtkWidget     *button = xfce_panel_create_toggle_button ();
  GtkWidget     *item;
  WorkspaceMenu *menu;

  gtk_container_add (GTK_CONTAINER (plugin), button);
  xfce_panel_plugin_add_action_widget (plugin, button);
  /* take the full panel height even when the panel has several rows */
  xfce_panel_plugin_set_small (plugin, FALSE);

  menu = workspace_menu_new (button);
  workspace_menu_set_position_func (menu, position_popup, plugin);
  workspace_menu_set_vertical (menu, xfce_panel_plugin_get_mode (plugin)
                                     == XFCE_PANEL_PLUGIN_MODE_VERTICAL);
  gtk_widget_show (button);

  g_signal_connect (workspace_menu_get_popup (menu), "show", G_CALLBACK (popup_shown), plugin);
  g_signal_connect (workspace_menu_get_popup (menu), "hide", G_CALLBACK (popup_hidden), plugin);
  g_signal_connect (plugin, "size-changed", G_CALLBACK (size_changed), NULL);
  g_signal_connect (plugin, "mode-changed", G_CALLBACK (mode_changed), menu);
  g_signal_connect (plugin, "free-data", G_CALLBACK (free_data), menu);

  /* right-click menu of the plugin */
  item = gtk_menu_item_new_with_mnemonic ("Workspace _Settings…");
  g_signal_connect (item, "activate", G_CALLBACK (open_settings), plugin);
  gtk_widget_show (item);
  xfce_panel_plugin_menu_insert_item (plugin, GTK_MENU_ITEM (item));
}

XFCE_PANEL_PLUGIN_REGISTER (construct);
