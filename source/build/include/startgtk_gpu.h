#pragma once

#include "dynamicgtk.h"
#include "video_gpu.h"
#include "renderer_types.h"

#include <algorithm>

class GtkGpuPicker
{
public:
    void begin()
    {
        removeWidgets();
        m_renderer = -1;
        std::fill_n(m_pending, REND_METAL + 1, -1);
    }

    void update(GtkWidget *table, int renderer)
    {
        // Both OpenGL renderers use the same device list.
        if (renderer == REND_POLYMER)
            renderer = REND_POLYMOST;
        if (renderer == m_renderer)
            return;

        if (m_combo)
        {
            m_pending[m_renderer] = gtk_combo_box_get_active(GTK_COMBO_BOX(m_combo));
            removeWidgets();
        }

        m_renderer = renderer;
        int const count = videoGetGpuCount(renderer);
        if (count == 0)
            return;

        m_label = gtk_label_new_with_mnemonic("_GPU:");
        gtk_misc_set_alignment(GTK_MISC(m_label), 0.3, 0);
        gtk_table_attach(GTK_TABLE(table), m_label, 0, 1, 1, 2, GTK_FILL, (GtkAttachOptions)0, 4, 7);

        auto list = gtk_list_store_new(1, G_TYPE_STRING);
        m_combo = gtk_combo_box_new_with_model(GTK_TREE_MODEL(list));
        g_object_unref(G_OBJECT(list));
        auto cell = gtk_cell_renderer_text_new();
        gtk_cell_layout_pack_start(GTK_CELL_LAYOUT(m_combo), cell, FALSE);
        gtk_cell_layout_set_attributes(GTK_CELL_LAYOUT(m_combo), cell, "text", 0, nullptr);
        gtk_table_attach(GTK_TABLE(table), m_combo, 1, 3, 1, 2,
                         (GtkAttachOptions)(GTK_EXPAND | GTK_FILL), (GtkAttachOptions)0, 4, 0);
        gtk_label_set_mnemonic_widget(GTK_LABEL(m_label), m_combo);

        for (int i = 0; i < count; ++i)
        {
            GtkTreeIter iter;
            gtk_list_store_append(list, &iter);
            gtk_list_store_set(list, &iter, 0, videoGetGpuName(renderer, i), -1);
        }

        int const pending = m_pending[renderer];
        gtk_combo_box_set_active(GTK_COMBO_BOX(m_combo), pending >= 0 ? pending : videoGetGpuIndex(renderer));
        gtk_widget_show(m_label);
        gtk_widget_show(m_combo);
    }

    void accept() const
    {
        if (m_combo)
        {
            int const index = gtk_combo_box_get_active(GTK_COMBO_BOX(m_combo));
            // A missing saved GPU may be available again on the next launch.
            if (index >= 0 && index != videoGetGpuIndex(m_renderer))
                videoSetGpuIndex(m_renderer, index);
        }
    }

private:
    void removeWidgets()
    {
        if (!m_combo)
            return;
        gtk_widget_destroy(m_combo);
        gtk_widget_destroy(m_label);
        m_combo = m_label = nullptr;
    }

    GtkWidget *m_label = nullptr;
    GtkWidget *m_combo = nullptr;
    int m_renderer = -1;
    int m_pending[REND_METAL + 1];
};
