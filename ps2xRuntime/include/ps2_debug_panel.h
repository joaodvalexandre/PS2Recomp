#ifndef PS2_DEBUG_PANEL_H
#define PS2_DEBUG_PANEL_H

class PS2Runtime;

class PS2DebugPanel
{
public:
    void initialize();
    void shutdown();
    void draw(PS2Runtime &runtime);

    bool isVisible() const { return m_visible; }
    void setVisible(bool visible) { m_visible = visible; }
    void toggleVisible() { m_visible = !m_visible; }
    // MKSM: F1 opens the panel only for a developer (PS2X_DEBUG_PANEL=1); a player's build keeps it closed
    static bool keyAllowed(const char *setting) { return setting && setting[0] == '1' && setting[1] == '\0'; }

private:
    bool m_initialized = false;
    // MKSM: hidden at start so that the window shows the game; F1 shows and hides it.
    bool m_visible = false;
    bool m_showRegisters = true;
    unsigned int m_memoryAddress = 0x00100000u;
    unsigned int m_memoryBytes = 0x100u;
};

#endif // PS2_DEBUG_PANEL_H
