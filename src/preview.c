/*
 * Workspace Menu - a plain window holding the same button the panel gets.
 * Lets you try the drop-down without installing the plugin: `make preview`.
 */
#include "workspace-menu.h"

int
main (int argc, char **argv)
{
  GtkWidget     *window, *button;
  WorkspaceMenu *menu;

  gtk_init (&argc, &argv);

  window = gtk_window_new (GTK_WINDOW_TOPLEVEL);
  gtk_window_set_title (GTK_WINDOW (window), "Workspace Menu preview");
  gtk_container_set_border_width (GTK_CONTAINER (window), 12);
  g_signal_connect (window, "destroy", G_CALLBACK (gtk_main_quit), NULL);

  button = gtk_toggle_button_new ();
  gtk_container_add (GTK_CONTAINER (window), button);
  menu = workspace_menu_new (button);

  gtk_widget_show_all (window);
  gtk_main ();

  workspace_menu_free (menu);

  return 0;
}
