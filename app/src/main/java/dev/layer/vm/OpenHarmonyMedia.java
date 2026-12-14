package dev.layer.vm;

import java.io.*;
import java.nio.charset.StandardCharsets;
import java.util.Locale;
import java.util.zip.GZIPInputStream;
import java.util.zip.ZipException;

/** Decode the outer gzip only. The native scanner maps volumes in the TAR in place. */
final class OpenHarmonyMedia {
    private static final String ROOT="openharmony-qemu-x86_64-x86_64_virt";
    static final long LIMIT=16L<<30;

    static boolean compressed(String name){
        String lower=name.toLowerCase(Locale.ROOT);
        return lower.endsWith(".tar.gz") || lower.endsWith(".tgz");
    }

    static InputStream open(InputStream source) throws IOException {
        BufferedInputStream stream=null;
        try{
            stream=new BufferedInputStream(new GZIPInputStream(new BufferedInputStream(source,65536),65536),65536);
            byte[] head=new byte[512];
            stream.mark(head.length);
            new DataInputStream(stream).readFully(head);
            stream.reset();
            int end=0;
            while(end<100 && head[end]!='/' && head[end]!=0)end++;
            String root=new String(head,0,end,StandardCharsets.US_ASCII);
            if(!(root.equals(ROOT) || root.equals(ROOT+"-phone") || root.equals(ROOT+"-2in1"))
                || !"ustar".equals(new String(head,257,5,StandardCharsets.US_ASCII)))
                throw new IOException("仅支持 OpenHarmony x86_64_virt 压缩包");
            return stream;
        }catch(IOException e){
            if(stream!=null)stream.close();
            if(e instanceof ZipException || e instanceof EOFException)
                throw new IOException("压缩包损坏或不完整",e);
            throw e;
        }
    }
    private OpenHarmonyMedia(){}
}
