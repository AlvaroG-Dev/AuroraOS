package org.aurora;

import java.io.*;
import java.lang.instrument.*;
import java.lang.reflect.Method;
import java.security.ProtectionDomain;
import java.util.*;

/**
 * El selector de archivos de Aurora en los programas Java (Swing y AWT). aurora-run añade
 * este agente a cada `java`. Pone una llamada a {@link Selector} al principio de
 * JFileChooser.showDialog y de Dialog.show (por donde pasa FileDialog); si Selector no puede
 * ocuparse, sigue el código de siempre. No depende de la versión de Java (8 en adelante).
 */
public final class Agent implements ClassFileTransformer {
  public static void premain(String args, Instrumentation inst) {
    try {
      open(inst);
      inst.addTransformer(new Agent());
    } catch (Throwable t) { // sin selector de Aurora, pero el programa arranca
    }
  }

  /** Java 9+: deja a Selector mirar la ventana X11 de cada componente. */
  private static void open(Instrumentation inst) throws Exception {
    Class<?> module, layer;
    try {
      module = Class.forName("java.lang.Module");
      layer = Class.forName("java.lang.ModuleLayer");
    } catch (ClassNotFoundException e) {
      return; // Java 8
    }
    Object boot = layer.getMethod("boot").invoke(null);
    Optional<?> desktop = (Optional<?>) layer.getMethod("findModule", String.class).invoke(boot, "java.desktop");
    if (!desktop.isPresent())
      return;
    Object mine = Class.class.getMethod("getModule").invoke(Class.forName("org.aurora.Selector", false, null));
    Map<String, Set<Object>> opens = new HashMap<>();
    for (String p : new String[] {"java.awt", "sun.awt.X11"})
      if (((Set<?>) module.getMethod("getPackages").invoke(desktop.get())).contains(p))
        opens.put(p, Collections.singleton(mine));
    Method m = Instrumentation.class.getMethod("redefineModule", module, Set.class, Map.class, Map.class, Set.class, Map.class);
    m.invoke(inst, desktop.get(), Collections.emptySet(), Collections.emptyMap(), opens, Collections.emptySet(), Collections.emptyMap());
  }

  @Override
  public byte[] transform(ClassLoader l, String name, Class<?> c, ProtectionDomain d, byte[] b) {
    try {
      if (l != null || name == null)
        return null;
      if (name.equals("javax/swing/JFileChooser"))
        return new Patch(b).run("showDialog", "(Ljava/awt/Component;Ljava/lang/String;)I", true);
      if (name.equals("java/awt/Dialog"))
        return new Patch(b).run("show", "()V", false);
    } catch (Throwable t) {
    }
    return null;
  }

  /** Inserta código al principio de un método, sin bibliotecas que puedan chocar con las del programa. */
  private static final class Patch {
    private final DataInputStream in;
    private final byte[] b;
    private final ByteArrayOutputStream extra = new ByteArrayOutputStream();
    private final DataOutputStream cp = new DataOutputStream(extra);
    private final Map<Integer, String> utf = new HashMap<>();
    private int next;
    private byte[] code;
    private boolean done;

    Patch(byte[] b) {
      this.b = b;
      in = new DataInputStream(new ByteArrayInputStream(b));
    }

    private int utf8(String s) throws IOException {
      cp.writeByte(1);
      cp.writeUTF(s);
      return next++;
    }

    private int method(String name, String desc) throws IOException {
      int cn = utf8("org/aurora/Selector"), n = utf8(name), t = utf8(desc);
      cp.writeByte(7);
      cp.writeShort(cn);
      int k = next++;
      cp.writeByte(12);
      cp.writeShort(n);
      cp.writeShort(t);
      int nt = next++;
      cp.writeByte(10);
      cp.writeShort(k);
      cp.writeShort(nt);
      return next++;
    }

    byte[] run(String name, String desc, boolean swing) throws IOException {
      in.readInt();
      in.readInt();
      int count = next = in.readUnsignedShort();
      for (int i = 1; i < count; i++) {
        int tag = in.readUnsignedByte();
        switch (tag) {
          case 1: utf.put(i, in.readUTF()); break;
          case 3: case 4: case 9: case 10: case 11: case 12: case 17: case 18: in.readInt(); break;
          case 5: case 6: in.readLong(); i++; break;
          case 7: case 8: case 16: case 19: case 20: in.readUnsignedShort(); break;
          case 15: in.readByte(); in.readUnsignedShort(); break;
          default: return null;
        }
      }
      int cpEnd = b.length - in.available();
      // El código, con un número de bytes múltiplo de 4 (lo exigen los switch).
      int ask = method(swing ? "swing" : "awt", swing ? "(Ljava/lang/Object;Ljava/lang/Object;Ljava/lang/String;)Z" : "(Ljava/lang/Object;)Z");
      int res = swing ? method("result", "()I") : 0;
      code = swing
          ? new byte[] {0, 0, 0, 0x2a, 0x2b, 0x2c, (byte) 0xb8, (byte) (ask >> 8), (byte) ask, (byte) 0x99, 0, 7,
                        (byte) 0xb8, (byte) (res >> 8), (byte) res, (byte) 0xac}
          : new byte[] {0x2a, (byte) 0xb8, (byte) (ask >> 8), (byte) ask, (byte) 0x99, 0, 4, (byte) 0xb1};
      int smt = utf8("StackMapTable");

      ByteArrayOutputStream body = new ByteArrayOutputStream();
      DataOutputStream o = new DataOutputStream(body);
      copy(o, 6);
      int ifs = in.readUnsignedShort();
      o.writeShort(ifs);
      copy(o, ifs * 2);
      for (int kind = 0; kind < 2; kind++) { // campos y métodos
        int n = in.readUnsignedShort();
        o.writeShort(n);
        for (int i = 0; i < n; i++) {
          copy(o, 2);
          int nm = in.readUnsignedShort(), ds = in.readUnsignedShort(), at = in.readUnsignedShort();
          o.writeShort(nm);
          o.writeShort(ds);
          o.writeShort(at);
          boolean hit = kind == 1 && name.equals(utf.get(nm)) && desc.equals(utf.get(ds));
          for (int a = 0; a < at; a++) {
            int an = in.readUnsignedShort(), len = in.readInt();
            o.writeShort(an);
            if (hit && "Code".equals(utf.get(an))) {
              byte[] nc = code(smt);
              o.writeInt(nc.length);
              o.write(nc);
              done = true;
            } else {
              o.writeInt(len);
              copy(o, len);
            }
          }
        }
      }
      copy(o, in.available());
      if (!done)
        return null;
      ByteArrayOutputStream out = new ByteArrayOutputStream();
      DataOutputStream h = new DataOutputStream(out);
      h.write(b, 0, 8);
      h.writeShort(next);
      h.write(b, 10, cpEnd - 10);
      h.write(extra.toByteArray());
      h.write(body.toByteArray());
      return out.toByteArray();
    }

    private void copy(DataOutputStream o, int n) throws IOException {
      byte[] t = new byte[n];
      in.readFully(t);
      o.write(t);
    }

    private byte[] code(int smt) throws IOException {
      final int N = code.length;
      ByteArrayOutputStream body = new ByteArrayOutputStream();
      DataOutputStream o = new DataOutputStream(body);
      o.writeShort(Math.max(3, in.readUnsignedShort()));
      copy(o, 2);
      int len = in.readInt();
      o.writeInt(len + N);
      o.write(code);
      copy(o, len);
      int ex = in.readUnsignedShort();
      o.writeShort(ex);
      for (int i = 0; i < ex; i++) {
        for (int k = 0; k < 3; k++)
          o.writeShort(in.readUnsignedShort() + N);
        copy(o, 2);
      }
      int at = in.readUnsignedShort();
      ByteArrayOutputStream ab = new ByteArrayOutputStream();
      DataOutputStream ao = new DataOutputStream(ab);
      int kept = 0;
      boolean frames = false;
      for (int a = 0; a < at; a++) {
        int an = in.readUnsignedShort(), al = in.readInt();
        String s = utf.get(an);
        if ("LineNumberTable".equals(s) || "LocalVariableTable".equals(s) || "LocalVariableTypeTable".equals(s)) {
          int n = in.readUnsignedShort(), rest = "LineNumberTable".equals(s) ? 2 : 8;
          ao.writeShort(an);
          ao.writeInt(al);
          ao.writeShort(n);
          for (int i = 0; i < n; i++) {
            ao.writeShort(in.readUnsignedShort() + N);
            copy(ao, rest);
          }
          kept++;
        } else if ("StackMapTable".equals(s)) {
          byte[] f = frames(N);
          ao.writeShort(an);
          ao.writeInt(f.length);
          ao.write(f);
          kept++;
          frames = true;
        } else { // anotaciones de tipos: no hacen falta para ejecutar
          in.skipBytes(al);
        }
      }
      if (!frames) {
        ao.writeShort(smt);
        ao.writeInt(3);
        ao.writeShort(1);
        ao.writeByte(N);
        kept++;
      }
      o.writeShort(kept);
      o.write(ab.toByteArray());
      return body.toByteArray();
    }

    /** Un marco nuevo donde empieza el código original; el primero de los de antes se cuenta desde él. */
    private byte[] frames(int N) throws IOException {
      ByteArrayOutputStream body = new ByteArrayOutputStream();
      DataOutputStream o = new DataOutputStream(body);
      int n = in.readUnsignedShort();
      for (int i = 0; i < n; i++) {
        int t = in.readUnsignedByte();
        int delta = t < 64 ? t : t < 128 ? t - 64 : in.readUnsignedShort();
        int base = t < 64 ? 251 : t < 128 ? 247 : t; // la forma larga vale para todos
        if (i == 0) {
          if (delta == 0) { // ya había un marco justo ahí
            delta = N;
            o.writeShort(n);
          } else {
            o.writeShort(n + 1);
            o.writeByte(N);
            delta--;
          }
        }
        o.writeByte(base);
        o.writeShort(delta);
        if (base == 247) {
          types(o, 1, N);
        } else if (base > 251 && base < 255) {
          types(o, base - 251, N);
        } else if (base == 255) {
          for (int k = 0; k < 2; k++) {
            int c = in.readUnsignedShort();
            o.writeShort(c);
            types(o, c, N);
          }
        }
      }
      if (n == 0) {
        o.writeShort(1);
        o.writeByte(N);
      }
      return body.toByteArray();
    }

    private void types(DataOutputStream o, int n, int N) throws IOException {
      for (int i = 0; i < n; i++) {
        int t = in.readUnsignedByte();
        o.writeByte(t);
        if (t == 7)
          copy(o, 2);
        else if (t == 8)
          o.writeShort(in.readUnsignedShort() + N);
      }
    }
  }
}
