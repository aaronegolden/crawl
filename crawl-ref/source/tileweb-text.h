#ifdef USE_TILE_WEB
#pragma once

#include <string>

class WebTextArea
{
public:
    WebTextArea(string name);
    virtual ~WebTextArea();

    void resize(int mx, int my);

    void clear();

    void put_character(char32_t chr, int fg, int bg, int x, int y);

    void send(bool force = false);

#ifdef MULTIPLAYER
    void swap_with(WebTextArea &other)
    {
        std::swap(mx, other.mx);
        std::swap(my, other.my);
        std::swap(m_cbuf, other.m_cbuf);
        std::swap(m_abuf, other.m_abuf);
        std::swap(m_old_cbuf, other.m_old_cbuf);
        std::swap(m_old_abuf, other.m_old_abuf);
        std::swap(m_client_side_name, other.m_client_side_name);
        std::swap(m_dirty, other.m_dirty);
    }
#endif

    int mx, my; // Size

protected:
    char32_t *m_cbuf; // Character buffer
    uint8_t *m_abuf; // Color buffer

    char32_t *m_old_cbuf;
    uint8_t *m_old_abuf;

    string m_client_side_name;

    bool m_dirty;

    virtual void on_resize();
};

#endif
