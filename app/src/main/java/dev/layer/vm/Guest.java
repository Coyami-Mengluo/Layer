package dev.layer.vm;

import java.io.*;
import java.util.*;
import android.util.AtomicFile;
import org.json.*;

final class Guest {
    static final int FLOPPY=1, HARD=2, CD=3, LINUX=4;
    final File dir;
    final String id;
    String name,format,kindText,params;
    long size,added;
    int kind, ram, blank;
    boolean fromDisk;

    Guest(File folder){dir=folder;id=folder.getName();}
    boolean lab(){return id.equals("lab");}
    boolean linux(){return kind==LINUX;}
    boolean canTarget(){return kind==FLOPPY||kind==CD||kind==LINUX;}
    boolean installedDisk(){return new File(dir,"target").isFile();}
    boolean hasInitrd(){return new File(dir,"initrd").isFile();}
    boolean bootable(){return kind>=FLOPPY&&kind<=LINUX;}
    String summary(){return "x86   ·   "+ram+" MiB   ·   "+format;}
    static String clean(String s){
        String v=s==null?"":s.replaceAll("[\\p{Cc}\\p{Cf}/\\\\]","").trim();
        if(v.codePointCount(0,v.length())>44)v=v.substring(0,v.offsetByCodePoints(0,44));
        return v.isEmpty()?"新虚拟机":v;
    }
    static Guest examine(File folder,String label)throws IOException{
        Guest vm=new Guest(folder);
        String[] data=Core.inspect(new File(folder,"base").getPath()).split("\n");
        if(data.length!=4)throw new IOException("无法识别镜像");
        vm.kind=Integer.parseInt(data[0]);vm.format=data[1];vm.kindText=data[2];
        vm.size=Long.parseLong(data[3]);
        vm.name=clean(label.replaceFirst("(?i)\\.(img|ima|raw|bin|qcow2?|iso|vhd|disk|flp)$",""));
        vm.added=System.currentTimeMillis();
        vm.ram=vm.linux()?192:vm.kind==FLOPPY?16:64;
        vm.blank=0;
        vm.params=vm.linux()?"rdinit=/bin/sh":"";
        return vm;
    }
    private AtomicFile meta(){return new AtomicFile(new File(dir,"machine.json"));}
    void save()throws IOException{
        if(!bootable())throw new IOException("启动格式不支持");
        if(ram<4||ram>512||!Arrays.asList(0,32,64,128,256,512,1024,2048).contains(blank))
            throw new IOException("配置超出范围");
        if(params.length()>1000||params.contains("\u0000"))throw new IOException("启动参数过长");
        name=clean(name);
        if(canTarget()&&blank!=0&&!installedDisk()){
            try(RandomAccessFile f=new RandomAccessFile(new File(dir,"target.tmp"),"rw")){
                f.setLength(((long)blank)<<20);
            }
            if(!new File(dir,"target.tmp").renameTo(new File(dir,"target")))throw new IOException("无法新建磁盘");
        }
        if(!installedDisk())fromDisk=false;
        AtomicFile file=meta();FileOutputStream out=file.startWrite();
        try{
            String text=new JSONObject().put("title",name).put("format",format).put("type",kind)
                    .put("detail",kindText).put("bytes",size).put("added",added).put("memory",ram)
                    .put("target",blank).put("bootDisk",fromDisk).put("params",params).toString();
            out.write(text.getBytes("UTF-8"));file.finishWrite(out);
        }catch(Exception e){file.failWrite(out);throw new IOException("未能保存配置",e);}
    }
    static Guest load(File folder)throws IOException{
        Guest vm=new Guest(folder);
        try{
            JSONObject j=new JSONObject(new String(vm.meta().readFully(),"UTF-8"));
            vm.name=clean(j.getString("title"));vm.format=j.getString("format");vm.kind=j.getInt("type");
            vm.kindText=j.getString("detail");vm.size=j.getLong("bytes");vm.added=j.getLong("added");
            vm.ram=j.getInt("memory");vm.blank=j.optInt("target");
            vm.fromDisk=j.optBoolean("bootDisk")&&vm.installedDisk();
            vm.params=j.optString("params","");
            if(!new File(folder,"base").isFile()||!vm.bootable())throw new IOException("镜像缺失");
            return vm;
        }catch(JSONException e){throw new IOException("配置不完整",e);}
    }
    static String bytes(long bytes){
        if(bytes>=1073741824L)return String.format(Locale.ROOT,"%.2f GiB",bytes/1073741824.0);
        if(bytes>=1048576)return String.format(Locale.ROOT,"%.1f MiB",bytes/1048576.0);
        return ((bytes+1023)/1024)+" KiB";
    }
}
