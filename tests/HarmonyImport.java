package dev.layer.vm;

import java.io.*;
import java.nio.file.*;
import java.security.*;
import java.util.HexFormat;

/** Exercise the same streaming gzip reader as the app, without a multi-GiB heap. */
public final class HarmonyImport {
    public static void main(String[] args) throws Exception {
        Path archive=Path.of(args[0]);
        if (!OpenHarmonyMedia.compressed(archive.getFileName().toString()))
            throw new IOException("Expected .tar.gz or .tgz");
        MessageDigest sha=MessageDigest.getInstance("SHA-256");
        long total=0;
        try (InputStream file=Files.newInputStream(archive);
             InputStream in=OpenHarmonyMedia.open(file);
             OutputStream output=args.length==2 ?
                Files.newOutputStream(Path.of(args[1]), StandardOpenOption.CREATE_NEW, StandardOpenOption.WRITE) :
                OutputStream.nullOutputStream()) {
            byte[] buffer=new byte[512 * 1024];
            for(int n;(n=in.read(buffer))!=-1;){
                if(n==0 || n>OpenHarmonyMedia.LIMIT-total)
                    throw new IOException("OpenHarmony archive limit");
                total+=n;
                sha.update(buffer,0,n);
                output.write(buffer,0,n);
            }
        }
        System.out.println("OpenHarmony TAR "+total+" bytes, SHA-256 "+HexFormat.of().formatHex(sha.digest()));
    }
}
