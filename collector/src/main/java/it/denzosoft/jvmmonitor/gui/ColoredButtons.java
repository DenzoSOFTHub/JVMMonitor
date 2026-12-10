package it.denzosoft.jvmmonitor.gui;

import javax.swing.BorderFactory;
import javax.swing.JButton;
import javax.swing.plaf.basic.BasicButtonUI;
import java.awt.Color;

/**
 * Colored action buttons (green Start, red Stop, ...) with white text.
 * Some system look and feels (GTK on Linux, Aqua) ignore a button's background,
 * which leaves white text on a light button: invisible. BasicButtonUI always paints
 * the background, so the colored buttons look the same on every platform.
 */
public final class ColoredButtons {

    private static final Color BORDER = new Color(0, 0, 0, 60);

    private ColoredButtons() {
    }

    /** Call after setForeground(Color.WHITE); later setBackground() calls are still honored. */
    public static void style(JButton b) {
        b.setUI(new BasicButtonUI());
        b.setOpaque(true);
        b.setContentAreaFilled(true);
        b.setFocusPainted(false);
        b.setBorder(BorderFactory.createCompoundBorder(
                BorderFactory.createLineBorder(BORDER),
                BorderFactory.createEmptyBorder(4, 12, 4, 12)));
    }
}
