// Programa Java (Swing y AWT) de prueba de portal_host.py.
import java.awt.FileDialog;
import java.io.File;
import java.util.Arrays;
import javax.swing.*;
import javax.swing.filechooser.FileFilter;
import javax.swing.filechooser.FileNameExtensionFilter;

public class JavaApp {
  static int ticks, no;
  public static void main(String[] a) throws Exception {
    final String k = a[0];
    final JFrame w = new JFrame("java");
    SwingUtilities.invokeAndWait(() -> { w.setSize(400, 300); w.setVisible(true); });
    Thread.sleep(700);
    new Timer(20, e -> ticks++).start();
    Runnable go = () -> {
      JFileChooser c = new JFileChooser("/tmp") {
        @Override public void approveSelection() { if (k.equals("niega") && no++ == 0) return; super.approveSelection(); }
      };
      if (k.equals("save")) {
        FileFilter own = new FileFilter() {
          public boolean accept(File f) { return f.isDirectory() || f.getName().endsWith(".png") || f.getName().endsWith(".zzk"); }
          public String getDescription() { return "Propio (*.zzk)"; }
        };
        c.setDialogTitle("Guardar java"); c.setSelectedFile(new File("/tmp/a.txt"));
        c.addChoosableFileFilter(new FileNameExtensionFilter("Texto", "txt", "md")); c.addChoosableFileFilter(own);
        JPanel p = new JPanel(); p.add(new JLabel("vista previa")); c.setAccessory(p);
        int r = c.showSaveDialog(w);
        System.out.println(r + " " + c.getSelectedFile() + " " + (c.getFileFilter() == own) + " " + (ticks > 3));
      } else if (k.equals("awt")) {
        FileDialog d = new FileDialog(w, "Abrir awt", FileDialog.LOAD);
        d.setMultipleMode(true); d.setDirectory("/tmp"); d.setFilenameFilter((dir, n) -> n.endsWith(".csv")); d.setVisible(true);
        System.out.println(d.getDirectory() + " " + d.getFile() + " " + Arrays.toString(d.getFiles()));
      } else if (k.equals("dir")) {
        c.setFileSelectionMode(JFileChooser.DIRECTORIES_ONLY);
        System.out.println(c.showOpenDialog(w) + " " + c.getSelectedFile());
      } else {
        c.setMultiSelectionEnabled(true);
        System.out.println(c.showOpenDialog(w) + " " + Arrays.toString(c.getSelectedFiles()) + " " + no);
      }
    };
    if (k.equals("awt")) go.run(); else SwingUtilities.invokeAndWait(go);
    System.exit(0);
  }
}
