package org.aurora;

import java.awt.*;
import java.awt.event.ActionEvent;
import java.awt.event.ActionListener;
import java.io.*;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;
import javax.swing.*;
import javax.swing.filechooser.*;
import javax.swing.filechooser.FileFilter;

/** Traduce JFileChooser y FileDialog a una petición del selector de Aurora (ver {@link Agent}). */
public final class Selector {
  private static final ThreadLocal<Integer> RESULT = new ThreadLocal<>();
  private static final String[] EXTS = (
      "txt text md log csv tsv json xml yaml yml ini cfg conf properties toml html htm xhtml css js ts java kt class jar war py rb pl php c h cpp "
      + "cc hpp cs go rs swift sh bat sql pdf ps eps rtf doc docx odt xls xlsx ods ppt pptx odp epub tex bib png jpg jpeg gif bmp tif tiff webp "
      + "svg ico psd xcf raw mp3 wav ogg flac aac m4a mid midi mp4 mkv avi mov webm wmv mpg mpeg zip tar gz tgz bz2 xz 7z rar iso img bin dat "
      + "db sqlite mdb bak key pem crt cer p12 pfx jks gpg asc ttf otf stl obj step stp dxf dwg gcode 3mf blend nbt mca schem schematic litematic "
      + "mcworld rom nes gb gba sav prj project xsd xsl xslt wsdl dtd vcf ics eml gpx kml geojson shp mmap mm drawio puml dot graphml arff jasper "
      + "jrxml form").split(" ");

  private Selector() {}

  public static int result() {
    return RESULT.get();
  }

  // ---- Swing ----
  public static boolean swing(Object chooser, Object parent, String approve) {
    JFileChooser fc = (JFileChooser) chooser;
    try {
      // Un sistema de archivos propio del programa (remoto, dentro de un zip...) no existe para Aurora.
      if (GraphicsEnvironment.isHeadless() || fc.getFileSystemView().getClass().getClassLoader() != null)
        return false;
      if (approve != null) { // como el original
        fc.setApproveButtonText(approve);
        fc.setDialogType(JFileChooser.CUSTOM_DIALOG);
      }
      for (;;) {
        Boolean r = ask(fc, (Component) parent);
        if (r == null)
          return false;
        if (!r) {
          fc.cancelSelection();
          RESULT.set(JFileChooser.CANCEL_OPTION);
          return true;
        }
        if (!options(fc, (Component) parent)) {
          RESULT.set(JFileChooser.CANCEL_OPTION);
          return true;
        }
        // El programa puede negarse en approveSelection(): entonces se vuelve a preguntar.
        final boolean[] ok = {false};
        ActionListener l = new ActionListener() {
          @Override public void actionPerformed(ActionEvent e) {
            ok[0] |= JFileChooser.APPROVE_SELECTION.equals(e.getActionCommand());
          }
        };
        fc.addActionListener(l);
        try {
          fc.approveSelection();
        } finally {
          fc.removeActionListener(l);
        }
        if (ok[0]) {
          RESULT.set(JFileChooser.APPROVE_OPTION);
          return true;
        }
      }
    } catch (IOException | LinkageError e) {
      return false;
    }
  }

  private static Boolean ask(JFileChooser fc, Component parent) throws IOException {
    Request q = new Request();
    String title = fc.getDialogTitle(), accept = fc.getApproveButtonText();
    boolean save = fc.getDialogType() == JFileChooser.SAVE_DIALOG, multi = fc.isMultiSelectionEnabled();
    File sel = fc.getSelectedFile(), dir = fc.getCurrentDirectory();
    if (fc.getDialogType() == JFileChooser.CUSTOM_DIALOG) // no dice si abre o guarda
      save = sel != null && !sel.exists()
          || (accept + " " + title).toLowerCase().matches("(?s).*(save|export|guard|salv|enregistr|speicher|create|crear|write).*");
    int mode = fc.getFileSelectionMode();
    boolean folder = mode == JFileChooser.DIRECTORIES_ONLY;
    q.put("title", title);
    q.put("accept", accept);
    if (folder)
      q.put("folder", "1");
    else if (save)
      q.put("save", "1");
    else if (mode == JFileChooser.FILES_AND_DIRECTORIES)
      q.put("both", "1");
    if (multi && (folder || !save))
      q.put("multi", "1");
    if (sel != null && sel.isAbsolute() && sel.getParentFile() != null)
      dir = folder && sel.isDirectory() ? sel : sel.getParentFile();
    q.put("dir", dir == null ? null : dir.getAbsolutePath());
    if (save && !folder && sel != null)
      q.put("name", sel.getName());
    List<FileFilter> shown = new ArrayList<>();
    if (!folder) {
      for (FileFilter f : fc.getChoosableFileFilters()) {
        q.put("filter", f.getDescription() + "\u001f" + (f == fc.getAcceptAllFileFilter() ? "*" : globs(f, null, dir)));
        shown.add(f);
      }
      int cur = shown.indexOf(fc.getFileFilter());
      if (cur >= 0)
        q.put("current", "" + cur);
    }
    q.parent(parent);
    if (!q.run())
      return q.code == 1 ? Boolean.FALSE : null;
    if (q.files.isEmpty())
      return false;
    if (q.filter >= 0 && q.filter < shown.size())
      fc.setFileFilter(shown.get(q.filter));
    File first = q.files.get(0);
    if (first.getParentFile() != null)
      fc.setCurrentDirectory(first.getParentFile());
    if (multi)
      fc.setSelectedFiles(q.files.toArray(new File[0]));
    else
      fc.setSelectedFile(first);
    return true;
  }

  /** Los controles que el programa añadió al diálogo (setAccessory): salen después, en su ventana. */
  private static boolean options(final JFileChooser fc, final Component parent) {
    final JComponent a = fc.getAccessory();
    if (a == null || !editable(a))
      return true;
    final Container home = a.getParent();
    final int[] r = {JOptionPane.OK_OPTION};
    Runnable show = new Runnable() {
      @Override public void run() {
        r[0] = JOptionPane.showConfirmDialog(parent, a, fc.getDialogTitle(), JOptionPane.OK_CANCEL_OPTION, JOptionPane.PLAIN_MESSAGE);
        if (home != null)
          home.add(a);
      }
    };
    show.run();
    return r[0] == JOptionPane.OK_OPTION;
  }

  private static boolean editable(Component c) {
    if (c instanceof JToggleButton || c instanceof JComboBox || c instanceof JSpinner || c instanceof JSlider
        || c instanceof JList || c instanceof JTable || (c instanceof javax.swing.text.JTextComponent && ((javax.swing.text.JTextComponent) c).isEditable()))
      return c.isEnabled() && c.isVisible();
    if (c instanceof Container)
      for (Component k : ((Container) c).getComponents())
        if (editable(k))
          return true;
    return false;
  }

  // ---- AWT ----
  public static boolean awt(Object dialog) {
    if (!(dialog instanceof FileDialog))
      return false;
    FileDialog d = (FileDialog) dialog;
    try {
      if (GraphicsEnvironment.isHeadless())
        return false;
      Request q = new Request();
      boolean save = d.getMode() == FileDialog.SAVE;
      File dir = d.getDirectory() == null ? null : new File(d.getDirectory());
      q.put("title", d.getTitle());
      if (save)
        q.put("save", "1");
      else if (d.isMultipleMode())
        q.put("multi", "1");
      q.put("dir", dir == null ? null : dir.getAbsolutePath());
      q.put("name", d.getFile() == null ? null : new File(d.getFile()).getName());
      if (d.getFilenameFilter() != null) {
        String g = globs(null, d.getFilenameFilter(), dir);
        if (!g.equals("*"))
          q.put("filter", "\u001f" + g);
      }
      q.parent(d.getOwner());
      if (!q.run() && q.code != 1)
        return false;
      File[] all = q.files.toArray(new File[0]);
      if (all.length > 0)
        d.setDirectory(all[0].getParent() + File.separator);
      d.setFile(all.length > 0 ? all[0].getName() : null);
      try {
        Field f = FileDialog.class.getDeclaredField("files");
        f.setAccessible(true);
        f.set(d, all);
      } catch (ReflectiveOperationException | RuntimeException e) { // getFile() basta
      }
      return true;
    } catch (IOException | LinkageError e) {
      return false;
    }
  }

  /** Un filtro es código del programa: se le pregunta por las extensiones corrientes. */
  private static String globs(FileFilter f, FilenameFilter nf, File dir) {
    StringBuilder s = new StringBuilder();
    if (f instanceof FileNameExtensionFilter) {
      for (String e : ((FileNameExtensionFilter) f).getExtensions())
        s.append(s.length() > 0 ? ";" : "").append("*.").append(e);
      return s.toString();
    }
    if (dir == null)
      dir = new File(System.getProperty("user.home", "/"));
    try {
      if (accepts(f, nf, dir, "aurora.zzqx"))
        return "*";
      for (String e : EXTS)
        if (accepts(f, nf, dir, "aurora." + e))
          s.append(s.length() > 0 ? ";" : "").append("*.").append(e);
      // Y por las de lo que ya hay en la carpeta, y las que nombre la descripción.
      List<String> more = new ArrayList<>();
      String[] names = dir.list();
      for (int i = 0; names != null && i < names.length && i < 2000; i++)
        more.add(names[i]);
      if (f != null && f.getDescription() != null)
        for (String w : f.getDescription().split("[^A-Za-z0-9.*_-]+"))
          if (w.matches("\\*?\\.[A-Za-z0-9_.-]+"))
            more.add("aurora" + w.substring(w.indexOf('.')));
      for (String n : more) {
        int p = n.lastIndexOf('.');
        String g = p > 0 ? "*" + n.substring(p) : null;
        if (g != null && !(";" + s + ";").contains(";" + g + ";") && !new File(dir, n).isDirectory() && accepts(f, nf, dir, n))
          s.append(s.length() > 0 ? ";" : "").append(g);
      }
    } catch (RuntimeException e) { // un filtro que mira dentro del archivo
      return "*";
    }
    return s.length() == 0 ? "*" : s.toString();
  }

  private static boolean accepts(FileFilter f, FilenameFilter nf, File dir, String n) {
    return f != null ? f.accept(new File(dir, n)) : nf.accept(dir, n);
  }

  // ---- Petición ----
  private static final class Request {
    private final ByteArrayOutputStream req = new ByteArrayOutputStream();
    final List<File> files = new ArrayList<>();
    int filter = -1, code = 2;

    void put(String k, String v) throws IOException {
      if (v != null)
        req.write((k + "=" + v.replace("\0", "") + "\0").getBytes(StandardCharsets.UTF_8));
    }

    /** La ventana X11 de la que cuelga; si no se sabe, el selector sale sobre la de delante. */
    void parent(Component c) throws IOException {
      Window w = c == null ? null : c instanceof Window ? (Window) c : SwingUtilities.getWindowAncestor(c);
      if (w == null)
        w = KeyboardFocusManager.getCurrentKeyboardFocusManager().getActiveWindow();
      try {
        Field f = Component.class.getDeclaredField("peer");
        f.setAccessible(true);
        Object peer = w == null ? null : f.get(w);
        for (Class<?> k = peer == null ? null : peer.getClass(); k != null; k = k.getSuperclass())
          if (k.getName().equals("sun.awt.X11.XBaseWindow")) {
            Method m = k.getDeclaredMethod("getWindow");
            m.setAccessible(true);
            put("parent", "x11:" + Long.toHexString((Long) m.invoke(peer)));
          }
      } catch (ReflectiveOperationException | RuntimeException e) {
      }
    }

    boolean run() throws IOException {
      String exe = System.getenv("AURORA_PORTAL");
      ProcessBuilder pb = new ProcessBuilder(exe != null ? exe : "/usr/libexec/aurora-portal", "--selector");
      pb.redirectError(new File("/dev/null"));
      final Process p = pb.start();
      try (OutputStream o = p.getOutputStream()) {
        req.writeTo(o);
      }
      final ByteArrayOutputStream ans = new ByteArrayOutputStream();
      final Thread t = new Thread("selector de Aurora") {
        @Override public void run() {
          byte[] b = new byte[4096];
          try (InputStream i = p.getInputStream()) {
            for (int n; (n = i.read(b)) > 0;)
              ans.write(b, 0, n);
            code = p.waitFor();
          } catch (IOException | InterruptedException e) {
          }
        }
      };
      t.setDaemon(true);
      if (EventQueue.isDispatchThread()) { // las demás ventanas se siguen pintando
        final SecondaryLoop loop = Toolkit.getDefaultToolkit().getSystemEventQueue().createSecondaryLoop();
        EventQueue.invokeLater(new Runnable() { // ya dentro del bucle: no se puede adelantar
          @Override public void run() {
            t.start();
            Thread w = new Thread("selector de Aurora: fin") {
              @Override public void run() {
                waitFor(t);
                loop.exit();
              }
            };
            w.setDaemon(true);
            w.start();
          }
        });
        loop.enter();
      } else {
        t.start();
      }
      waitFor(t);
      for (String r : new String(ans.toByteArray(), StandardCharsets.UTF_8).split("\0"))
        if (r.startsWith("file="))
          files.add(new File(r.substring(5)));
        else if (r.startsWith("filter="))
          filter = Integer.parseInt(r.substring(7));
      return code == 0;
    }

    private static void waitFor(Thread t) {
      boolean again = false;
      for (;;)
        try {
          t.join();
          break;
        } catch (InterruptedException e) {
          again = true;
        }
      if (again)
        Thread.currentThread().interrupt();
    }
  }
}
