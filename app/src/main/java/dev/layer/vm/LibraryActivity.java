package dev.layer.vm;

import android.os.*;
import android.view.*;
import android.widget.*;
import android.content.*;
import android.graphics.*;
import android.graphics.drawable.GradientDrawable;
import android.text.InputType;
import android.text.InputFilter;
import android.net.Uri;
import java.io.*;
import java.util.*;

public final class LibraryActivity extends Ui {
    private LayerApp app;
    private Guest active;
    private String remembered,initrdTarget;
    private FrameLayout overlay;
    private boolean editing;
    private String overlayKind="";
    private int lastWidth,lastHeight;
    private TextView progressLabel;
    private ProgressBar progress;
    private int scrollY;
    private ScrollView libraryScroll;
    private boolean wasBusy;

    @Override public void onCreate(Bundle state){
        super.onCreate(state);app=(LayerApp)getApplication();root();
        remembered=getSharedPreferences("display",0).getString("last","lab");
        if(state!=null)initrdTarget=state.getString("initrdTarget");
    }
    @Override protected void onSaveInstanceState(Bundle out){
        super.onSaveInstanceState(out);out.putString("initrdTarget",initrdTarget);
    }
    @Override protected void onResume(){
        super.onResume();app.listener=this::update;
        if(width()>0)update();
    }
    @Override protected void onPause(){app.listener=null;super.onPause();}
    @Override protected void resized(){
        if(lastWidth!=width()||lastHeight!=height()){
            lastWidth=width();lastHeight=height();
            if(overlay!=null)positionSheet();
            drawLibrary();
        }
        update();
    }
    private void update(){
        if(isFinishing()||width()<=0)return;
        if(app.busy&&!app.loading)getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        else getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        if(wasBusy!=app.busy||active==null){wasBusy=app.busy;drawLibrary();}
        if(app.busy&&!app.loading){
            if(!overlayKind.equals("progress"))importProgress();
            long done=app.done,total=app.total;
            progress.setIndeterminate(total==0);
            if(total>0)progress.setProgress((int)Math.min(1000,done*1000.0/total));
            progressLabel.setText(Guest.bytes(done)+(total>0?"  /  "+Guest.bytes(total):""));
            return;
        }
        if(overlayKind.equals("progress"))closeSheet();
        if(app.problem!=null){
            String reason=app.problem;app.problem=null;
            LinearLayout c=sheet("未能导入","problem");
            add(c,body(reason),MATCH,WRAP);gap(c,20);add(c,button(null,"知道了",true,this::closeSheet),MATCH,48);
        }else if(app.staged!=null&&!editing)configure(app.staged,true);
        else if(app.notice!=null){toast(app.notice);app.notice=null;drawLibrary();}
    }
    private void remember(Guest vm){
        remembered=vm.id;active=vm;
        getSharedPreferences("display",0).edit().putString("last",remembered).apply();
    }
    private void select(Guest vm){
        if(app.busy)return;
        remember(vm);scrollY=0;
        if(libraryScroll!=null)libraryScroll.scrollTo(0,0);
        drawLibrary();
    }
    private void launch(Guest vm){
        if(app.busy)return;
        remember(vm);
        startActivity(new Intent(this,ConsoleActivity.class).putExtra("guest",vm.id));
    }
    private void drawLibrary(){
        if(libraryScroll!=null)scrollY=libraryScroll.getScrollY();
        content.removeAllViews();
        Guest now=app.find(remembered);
        active=now!=null?now:app.machines.isEmpty()?null:app.machines.get(0);
        int w=width(),h=height();
        boolean wide=w>=710&&h>330;
        int margin=w>=810?32:w>=480?24:w<340?14:20;
        LinearLayout page=col();pad(page,margin,0,margin,0);
        content.addView(page,at(w>1140?1140:MATCH,MATCH,Gravity.CENTER_HORIZONTAL));
        LinearLayout bar=row();int barSize=h<490?56:h<645?62:78;
        add(page,bar,MATCH,barSize);
        add(bar,new Prism(this,1,true),36,36);gap(bar,8);
        TextView brand=label("Layer",30,750,PAPER);brand.setLetterSpacing(-.048f);
        add(bar,brand,WRAP,WRAP);spring(bar);
        add(bar,circle("gear","设置",this::preferences),44,44);
        if(active==null){
            TextView title=center(app.loading?"正在载入…":"还没有虚拟机",16,500,MIST);
            stretch(page,title,MATCH,0);
            if(!app.busy){add(page,button("plus","导入镜像",true,this::choose),MATCH,52);gap(page,20);}
            return;
        }
        if(wide){
            LinearLayout both=row();stretch(page,both,MATCH,0);
            int colSize=Math.min((int)(Math.min(w,1140)*.365),370);
            LinearLayout leftList=col();
            libraryScroll=scroll(leftList);pad(libraryScroll,0,4,0,20);
            add(both,libraryScroll,colSize,MATCH);gap(both,24);
            list(leftList,true);
            LinearLayout rightDetail=col();
            int heroHeight=Math.min(480,Math.max(h-barSize-48,320));
            rightDetail.addView(hero(active,heroHeight),lp(MATCH,heroHeight));
            ScrollView rightScroll=scroll(rightDetail);pad(rightScroll,0,5,0,20);
            stretch(both,rightScroll,0,MATCH);
        }else{
            LinearLayout inner=col();
            int heroHeight=Math.max(255,Math.min(408,(int)(h*.473)));
            if(getResources().getConfiguration().fontScale>1.2f)heroHeight+=24;
            add(inner,hero(active,heroHeight),MATCH,heroHeight);
            gap(inner,h>700?25:18);list(inner,false);gap(inner,20);
            libraryScroll=scroll(inner);stretch(page,libraryScroll,MATCH,0);
        }
        int prev=scrollY;ScrollView sv=libraryScroll;
        sv.post(()->{if(libraryScroll==sv)sv.scrollTo(0,prev);});
    }
    private View hero(Guest g,int height){
        FrameLayout hero=new FrameLayout(this);glass(hero,35,4);
        LinearLayout main=box(LinearLayout.VERTICAL,Gravity.CENTER_HORIZONTAL);
        boolean shortCard=height<305;
        pad(main,19,shortCard?13:19,19,shortCard?13:18);hero.addView(main,at(MATCH,MATCH,Gravity.CENTER));
        final Prism art=new Prism(this,g.kind,false);
        stretch(main,art,MATCH,0);
        gap(main,5);
        add(main,center(g.name,26,700,PAPER),MATCH,WRAP);gap(main,5);
        add(main,center(g.summary(),13,500,0xffd4def6),MATCH,WRAP);
        gap(main,shortCard?13:21);
        add(main,button("play","启动",true,()->launch(g)),MATCH,52);
        LinearLayout state=row();
        View dot=new View(this);dot.setBackground(fill(0xff70f8d6,4));add(state,dot,7,7);gap(state,7);
        add(state,label("就绪",13,550,0xffecfbff),WRAP,WRAP);
        FrameLayout.LayoutParams badge=at(WRAP,36,Gravity.TOP|Gravity.START);badge.setMargins(dp(22),dp(13),0,0);
        hero.addView(state,badge);
        FrameLayout opts=new FrameLayout(this);
        opts.addView(icon("more",PAPER),at(23,23,Gravity.CENTER));
        click(opts,"管理 "+g.name,()->configure(g,false));
        FrameLayout.LayoutParams place=at(48,48,Gravity.TOP|Gravity.END);
        place.setMargins(0,dp(8),dp(7),0);hero.addView(opts,place);
        art.setAlpha(.92f);
        return hero;
    }
    private void list(LinearLayout box,boolean wide){
        LinearLayout section=row();add(box,section,MATCH,44);
        add(section,label("虚拟机",21,700,PAPER),WRAP,WRAP);gap(section,7);
        TextView count=center(""+app.machines.size(),12,600,MIST);count.setBackground(fill(0x26e6f3ff,11));
        add(section,count,Math.max(22,12+6*String.valueOf(app.machines.size()).length()),22);
        spring(section);
        LinearLayout plus=row();pad(plus,10,0,4,0);
        add(plus,icon("plus",BLUE),18,18);gap(plus,4);add(plus,label("新建",15,600,BLUE),WRAP,WRAP);
        click(plus,"新建虚拟机",this::choose);add(section,plus,WRAP,44);
        gap(box,10);
        LinearLayout card=col();glass(card,26,0);add(box,card,MATCH,WRAP);
        int i=0;
        for(Guest g:app.machines){
            if(i++>0)divider(card);
            LinearLayout row=row();pad(row,15,12,18,12);row.setMinimumHeight(dp(76));
            add(card,row,MATCH,WRAP);
            FrameLayout thumb=new FrameLayout(this);
            int[] pair=g.linux()?new int[]{0xffffb681,0xffdb5275}:g.lab()?new int[]{0xff68deff,0xff635afa}:
                g.kind==Guest.FLOPPY?new int[]{0xff89a2ff,0xff4943b6}:new int[]{0xff67e2eb,0xff157cad};
            GradientDrawable color=new GradientDrawable(GradientDrawable.Orientation.TL_BR,pair);
            color.setCornerRadius(dp(13));color.setStroke(Math.max(1,dp(.7f)),0x66ffffff);thumb.setBackground(color);
            thumb.addView(icon(g.lab()?"stack":g.linux()?"terminal":g.kind==Guest.FLOPPY?"screen":"disk",PAPER),at(25,25,Gravity.CENTER));
            add(row,thumb,45,45);gap(row,13);
            LinearLayout names=col();
            add(names,label(g.name,16,650,PAPER),MATCH,WRAP);gap(names,4);
            String sub=g.lab()?"内置演示":g.linux()?"Linux · x86":g.kindText;
            add(names,label(sub+"  ·  "+Guest.bytes(g.size),12,450,MIST),MATCH,WRAP);
            stretch(row,names,0,WRAP);gap(row,8);
            if(active==g){
                FrameLayout tick=new FrameLayout(this);tick.setBackground(fill(0xff9be6ff,14));
                tick.addView(icon("check",INK),at(15,15,Gravity.CENTER));add(row,tick,22,22);
            }else add(row,icon("next",CLOUD),18,18);
            click(row,g.name+(active==g?"，已选择":""),()->{if(g==active)configure(g,false);else select(g);});
        }
        gap(box,14);
        LinearLayout importRow=box(LinearLayout.HORIZONTAL,Gravity.CENTER_VERTICAL);
        glass(importRow,23,1);pad(importRow,16,14,18,14);
        FrameLayout square=new FrameLayout(this);square.setBackground(fill(0x2eb7d9ff,13));
        square.addView(icon("folder",0xffc5eaff),at(22,22,Gravity.CENTER));
        add(importRow,square,40,40);gap(importRow,12);
        LinearLayout text=col();add(text,label("导入镜像",15,600,PAPER),MATCH,WRAP);gap(text,3);
        add(text,label("ISO   ·   IMG   ·   QCOW2",12,450,MIST),MATCH,WRAP);
        stretch(importRow,text,0,WRAP);add(importRow,icon("next",MIST),18,18);
        click(importRow,"导入镜像",this::choose);add(box,importRow,MATCH,WRAP);
    }
    private void divider(LinearLayout card){
        View line=new View(this);line.setBackgroundColor(0x25d3e3ff);
        LinearLayout.LayoutParams p=lp(MATCH,1);p.height=1;p.leftMargin=dp(70);p.rightMargin=dp(16);
        card.addView(line,p);
    }
    private void choose(){
        if(app.busy)return;
        closeSheet();initrdTarget=null;
        pick();
    }
    private void pick(){
        Intent i=new Intent(Intent.ACTION_OPEN_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE)
            .setType("*/*").addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
        try{startActivityForResult(i,11);}catch(ActivityNotFoundException e){toast("未找到文件选择器");}
    }
    @Override protected void onActivityResult(int requestCode,int result,Intent data){
        super.onActivityResult(requestCode,result,data);
        if(requestCode!=11)return;
        String id=initrdTarget;initrdTarget=null;
        if(result!=RESULT_OK||data==null)return;
        Uri uri=data.getData();
        if(uri==null||!"content".equals(uri.getScheme())){toast("请选择本地文件");return;}
        Guest init=id!=null?app.find(id):null;
        if(id!=null&&init==null){toast("虚拟机不存在");return;}
        app.read(uri,init);
    }

    private LinearLayout sheet(String title,String kind){
        closeSheet();overlayKind=kind;
        overlay=new FrameLayout(this);overlay.setBackgroundColor(0x82030717);
        overlay.setOnClickListener(v->dismiss());
        canvas.addView(overlay,at(MATCH,MATCH,Gravity.CENTER));
        ScrollView s=new ScrollView(this);
        s.setVerticalScrollBarEnabled(false);s.setClickable(true);s.setClipToPadding(false);
        LinearLayout inner=col();pad(inner,22,18,22,24);
        s.addView(inner,new ScrollView.LayoutParams(MATCH,WRAP));glass(s,30,2);
        overlay.addView(s,at(MATCH,WRAP,Gravity.BOTTOM|Gravity.CENTER_HORIZONTAL));
        positionSheet();
        LinearLayout head=row();add(inner,head,MATCH,45);
        stretch(head,label(title,21,700,PAPER),0,WRAP);
        if(!kind.equals("progress"))add(head,circle("close","关闭",this::dismiss),40,40);
        gap(inner,16);
        s.setTranslationY(dp(24));s.setAlpha(.3f);s.animate().translationY(0).alpha(1).setDuration(190).start();
        return inner;
    }
    private void positionSheet(){
        if(overlay==null)return;
        overlay.setPadding(left+dp(10),top+dp(9),right+dp(10),bottom+dp(10));
        View inner=overlay.getChildAt(0);
        if(inner!=null)inner.setLayoutParams(at(Math.min(470,Math.max(180,width()-20)),WRAP,
            (width()>=570?Gravity.CENTER_VERTICAL:Gravity.BOTTOM)|Gravity.CENTER_HORIZONTAL));
    }
    private void dismiss(){
        if(overlay==null)return;
        if(overlayKind.equals("progress"))return;
        if(editing&&app.staged!=null)app.discard();
        closeSheet();
    }
    private void closeSheet(){
        if(overlay!=null){
            android.view.inputmethod.InputMethodManager ime=getSystemService(android.view.inputmethod.InputMethodManager.class);
            ime.hideSoftInputFromWindow(canvas.getWindowToken(),0);
            canvas.removeView(overlay);overlay=null;
        }
        overlayKind="";editing=false;
    }
    @Override public void onBackPressed(){if(overlay!=null)dismiss();else super.onBackPressed();}
    private void importProgress(){
        LinearLayout inner=sheet("正在导入","progress");
        progress=new ProgressBar(this,null,android.R.attr.progressBarStyleHorizontal);progress.setMax(1000);
        add(inner,progress,MATCH,12);gap(inner,8);
        progressLabel=label("",14,500,MIST);add(inner,progressLabel,MATCH,WRAP);gap(inner,20);
        add(inner,button(null,"取消导入",false,app::cancelImport),MATCH,48);
    }
    private void caption(LinearLayout sheet,String title){
        gap(sheet,15);add(sheet,label(title,13,500,MIST),MATCH,WRAP);gap(sheet,8);
    }
    private EditText field(LinearLayout sheet,String value,int limit){
        EditText e=new EditText(this);e.setSingleLine(true);e.setTextSize(16);
        e.setTextColor(PAPER);e.setInputType(InputType.TYPE_CLASS_TEXT|InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS);
        e.setText(value);e.setSelectAllOnFocus(true);e.setFilters(new InputFilter[]{new InputFilter.LengthFilter(limit)});
        e.setBackground(fill(0x4d050a1c,14));pad(e,14,0,12,0);add(sheet,e,MATCH,49);return e;
    }
    private interface Choice {void select(int index);}
    private void options(LinearLayout parent,String[] texts,int selected,Choice action){
        LinearLayout row=row();row.setBackground(fill(0x4d060d20,17));pad(row,4,4,4,4);
        add(parent,row,MATCH,48);
        TextView[] views=new TextView[texts.length];
        Choice update=which->{
            for(int k=0;k<views.length;k++){
                views[k].setBackground(fill(which==k?0xffc9e4ff:0x00000000,14));
                views[k].setTextColor(which==k?INK:MIST);views[k].setSelected(which==k);
            }
        };
        for(int k=0;k<texts.length;k++){
            final int n=k;
            views[k]=center(texts[k],14,600,MIST);stretch(row,views[k],0,MATCH);
            click(views[k],texts[k],()->{update.select(n);action.select(n);});
        }
        update.select(selected);
    }
    private void preferences(){
        LinearLayout inner=sheet("设置","prefs");
        add(inner,label("外观",14,500,MIST),MATCH,WRAP);gap(inner,9);
        options(inner,new String[]{"雾蓝","石墨","松绿"},sky.palette,i->{
            sky.palette=i;getSharedPreferences("display",0).edit().putInt("sky",i).apply();sky.refresh();
        });
        gap(inner,16);
        add(inner,button("download","USB 导入",false,this::usb),MATCH,46);
        caption(inner,"镜像支持");
        add(inner,body("支持 x86 BIOS 和部分 32 位 Linux 镜像。暂不支持 64 位系统、Windows、安卓刷机包或 IPSW。"),MATCH,WRAP);
        caption(inner,"关于");
        add(inner,label("Layer 0.1.0   ·   MIT",16,600,PAPER),MATCH,32);
        add(inner,body("本地运行，原镜像只读。"),MATCH,WRAP);
        gap(inner,16);add(inner,button(null,"开源许可",false,this::licenses),MATCH,48);
    }
    private void usb(){
        LinearLayout inner=sheet("USB 导入","usb");
        File folder=app.inboxUsb();
        if(folder==null){add(inner,body("设备存储不可用"),MATCH,WRAP);return;}
        File[] entries=folder.listFiles(f->f.isFile()&&!f.getName().startsWith(".")
            &&f.getName().toLowerCase(Locale.ROOT).matches(".+\\.(img|iso|qcow2|raw|ima|flp|bin)"));
        if(entries==null||entries.length==0){
            add(inner,body("将镜像放入以下目录，再点刷新。"),MATCH,WRAP);
            gap(inner,10);TextView path=body("Android/data/"+getPackageName()+"/files/Images");
            path.setTextIsSelectable(true);path.setTextColor(BLUE);add(inner,path,MATCH,WRAP);
        }else{
            Arrays.sort(entries,(a,b)->a.getName().compareToIgnoreCase(b.getName()));
            for(File entry:entries){
                LinearLayout r=row();add(r,icon("disk",BLUE),22,22);gap(r,12);
                stretch(r,label(entry.getName(),15,550,PAPER),0,WRAP);
                add(r,label(Guest.bytes(entry.length()),12,450,MIST),WRAP,WRAP);
                click(r,entry.getName(),()->{closeSheet();app.importUsb(entry);});
                add(inner,r,MATCH,53);
            }
        }
        gap(inner,15);add(inner,button(null,"刷新",false,this::usb),MATCH,47);
    }
    private void licenses(){
        LinearLayout inner=sheet("开源许可","license");
        try(BufferedReader r=new BufferedReader(new InputStreamReader(getAssets().open("LICENSE"),"UTF-8"))){
            StringBuilder s=new StringBuilder();String line;
            while((line=r.readLine())!=null)s.append(line).append('\n');
            TextView t=body(s.toString());t.setMaxLines(Integer.MAX_VALUE);add(inner,t,MATCH,WRAP);
        }catch(IOException e){add(inner,body("MIT · Layer contributors"),MATCH,WRAP);}
        add(inner,body("C++ 运行库声明见安装包 assets/LLVM-NOTICE。"),MATCH,WRAP);
    }
    private void configure(Guest g,boolean fresh){
        if(app.busy)return;
        LinearLayout inner=sheet(fresh?"新建虚拟机":"虚拟机设置","edit");editing=true;
        add(inner,label(g.kindText+"   ·   "+g.format+"   ·   "+Guest.bytes(g.size),14,500,BLUE),MATCH,WRAP);
        caption(inner,"名称");
        EditText name=field(inner,g.name,44);
        caption(inner,"内存  ·  MiB");
        final int[] memory={g.ram},size={g.blank};
        final boolean[] boot={g.fromDisk};
        int[] levels=g.linux()?new int[]{96,128,192,256,384}:new int[]{8,16,32,64,128};
        String[] values=new String[levels.length];int current=0;
        for(int i=0;i<levels.length;i++){values[i]=""+levels[i];if(levels[i]==g.ram)current=i;}
        options(inner,values,current,i->memory[0]=levels[i]);
        if(g.canTarget()&&!g.lab()){
            if(g.installedDisk()){
                caption(inner,"从哪里启动  ·  硬盘 "+g.blank+" MiB");
                options(inner,new String[]{"原镜像","虚拟硬盘"},boot[0]?1:0,i->boot[0]=i==1);
            }else{
                caption(inner,"添加空白硬盘");
                int[] sizes={0,64,256,512,2048};
                options(inner,new String[]{"不添加","64 M","256 M","512 M","2 G"},0,i->size[0]=sizes[i]);
            }
        }
        EditText params;
        if(g.linux()){
            caption(inner,"内核参数");params=field(inner,g.params,960);
            if(!fresh){
                gap(inner,10);
                add(inner,button(null,g.hasInitrd()?"更换初始内存盘":"选择外部 initrd",false,()->{
                    closeSheet();initrdTarget=g.id;pick();
                }),MATCH,46);
            }
        }else params=null;
        gap(inner,20);
        Runnable done=()->{
            try{
                String original=g.name,previousParams=g.params;int oldRam=g.ram,oldSize=g.blank;boolean oldBoot=g.fromDisk;
                g.ram=memory[0];g.blank=size[0];g.fromDisk=boot[0];
                g.name=Guest.clean(name.getText().toString());
                if(params!=null)g.params=params.getText().toString();
                try{
                    if(fresh)app.commit(g);else g.save();
                }catch(IOException e){
                    g.ram=oldRam;g.blank=oldSize;g.fromDisk=oldBoot;g.name=original;g.params=previousParams;throw e;
                }
                closeSheet();select(app.find(g.id));
            }catch(Exception e){toast(LayerApp.message(e));}
        };
        add(inner,button(null,fresh?"创建":"保存",true,done),MATCH,50);
        if(!fresh&&!g.lab()){
            gap(inner,6);TextView remove=center("删除虚拟机",15,500,0xffffb4b2);
            add(inner,remove,MATCH,44);click(remove,"删除虚拟机",()->confirmRemoval(g));
        }
    }
    private void confirmRemoval(Guest g){
        LinearLayout inner=sheet("删除虚拟机？","remove");
        add(inner,body("将移除「"+g.name+"」及其虚拟磁盘。外部原文件会保留。"),MATCH,WRAP);gap(inner,20);
        LinearLayout row=row();add(inner,row,MATCH,48);
        stretch(row,button(null,"取消",false,this::closeSheet),0,MATCH);gap(row,12);
        TextView remove=center("确认删除",16,650,PAPER);remove.setBackground(fill(0xffc84255,24));
        click(remove,"确认删除",()->{
            try{app.remove(g);closeSheet();select(app.machines.get(0));}
            catch(Exception e){toast(LayerApp.message(e));}
        });
        stretch(row,remove,0,MATCH);
    }
}
