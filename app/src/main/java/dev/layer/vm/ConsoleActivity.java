package dev.layer.vm;

import android.os.*;
import android.view.*;
import android.widget.*;
import android.graphics.Color;
import java.io.*;
import java.util.concurrent.*;
import java.util.concurrent.atomic.AtomicBoolean;

public final class ConsoleActivity extends Ui implements ConsoleView.Send {
    private Guest guest;
    private ConsoleView display;
    private final ArrayBlockingQueue<Integer> input=new ArrayBlockingQueue<>(1024);
    private final AtomicBoolean posted=new AtomicBoolean();
    private final Handler ui=new Handler(Looper.getMainLooper());
    private volatile boolean foreground,paused,quit,ended;
    private volatile String problem;
    private TextView state;
    private FrameLayout buttons;
    private boolean ready,extra,ctrl,immersive;
    private String title;
    private boolean leaving;
    private static final ExecutorService cpu=Executors.newSingleThreadExecutor();

    @Override public void onCreate(Bundle state){
        super.onCreate(state);
        try{
            String id=getIntent().getStringExtra("guest");
            guest=Guest.load(((LayerApp)getApplication()).directory(id));
        }catch(Exception e){toast("无法加载虚拟机");finish();return;}
        root();sky.setVisibility(View.GONE);canvas.setBackgroundColor(0xff03060d);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        display=new ConsoleView(this,this);title=guest.name;
        cpu.execute(this::execute);
    }
    @Override protected void onResume(){super.onResume();foreground=true;}
    @Override protected void onPause(){foreground=false;super.onPause();}
    @Override protected void onDestroy(){quit=true;super.onDestroy();}
    @Override public void onBackPressed(){
        if(immersive)setFull(false);else menu();
    }
    @Override protected void resized(){
        if(guest==null)return;
        if(display.getParent()!=null)((ViewGroup)display.getParent()).removeView(display);
        content.removeAllViews();
        LinearLayout main=col();content.addView(main,at(MATCH,MATCH,Gravity.CENTER));
        if(!immersive){
            LinearLayout bar=row();pad(bar,12,0,10,0);
            add(main,bar,MATCH,height()<420?49:62);
            add(bar,small("back","退出",this::menu),44,44);gap(bar,4);
            LinearLayout labels=col();stretch(bar,labels,0,WRAP);
            add(labels,label(guest.name,16,650,PAPER),MATCH,WRAP);
            state=label("",11,500,MIST);add(labels,state,MATCH,WRAP);status();
            add(bar,small("keyboard","键盘",display::keyboard),43,44);
            add(bar,small("screen","全屏",()->setFull(true)),43,44);
            add(bar,small("more","控制",this::menu),43,44);
        }
        stretch(main,display,MATCH,0);
        if(!immersive){
            buttons=new FrameLayout(this);add(main,buttons,MATCH,53);shortcuts();
        }else{
            FrameLayout.LayoutParams p=at(44,44,Gravity.TOP|Gravity.END);p.setMargins(0,dp(5),dp(5),0);
            View toggle=circle("more","退出全屏",()->setFull(false));toggle.setAlpha(.67f);content.addView(toggle,p);
        }
        display.requestFocus();
    }
    private View small(String glyph,String name,Runnable click){
        FrameLayout v=new FrameLayout(this);v.addView(icon(glyph,PAPER),at(22,22,Gravity.CENTER));
        click(v,name,click);return v;
    }
    private void setFull(boolean full){
        immersive=full;
        if(Build.VERSION.SDK_INT>=30){
            WindowInsetsController c=getWindow().getInsetsController();
            if(c!=null){
                c.setSystemBarsBehavior(WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
                if(full)c.hide(WindowInsets.Type.systemBars());else c.show(WindowInsets.Type.systemBars());
            }
        }else{
            int flags=View.SYSTEM_UI_FLAG_LAYOUT_STABLE|View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN|View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION;
            if(full)flags|=View.SYSTEM_UI_FLAG_FULLSCREEN|View.SYSTEM_UI_FLAG_HIDE_NAVIGATION|View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY;
            getWindow().getDecorView().setSystemUiVisibility(flags);
        }
        resized();
    }
    private void shortcuts(){
        if(buttons==null)return;
        buttons.removeAllViews();
        HorizontalScrollView scroll=new HorizontalScrollView(this);scroll.setHorizontalScrollBarEnabled(false);
        scroll.setFillViewport(true);buttons.addView(scroll,at(MATCH,MATCH,Gravity.BOTTOM));
        LinearLayout row=box(LinearLayout.HORIZONTAL,Gravity.CENTER);
        scroll.addView(row);pad(row,6,4,6,5);
        if(extra){
            shortcut(row,"ABC",()->{extra=false;shortcuts();});
            shortcut(row,"Del",()->special(KeyEvent.KEYCODE_FORWARD_DEL));
            for(int f=0;f<12;f++){
                final int num=f;
                shortcut(row,"F"+(f+1),()->special(KeyEvent.KEYCODE_F1+num));
            }
        }else{
            shortcut(row,"Esc",()->type("\u001b"));shortcut(row,"Tab",()->type("\t"));
            shortcut(row,ctrl?"Ctrl •":"Ctrl",()->{ctrl=!ctrl;shortcuts();});
            shortcut(row,"←",()->special(KeyEvent.KEYCODE_DPAD_LEFT));
            shortcut(row,"↑",()->special(KeyEvent.KEYCODE_DPAD_UP));
            shortcut(row,"↓",()->special(KeyEvent.KEYCODE_DPAD_DOWN));
            shortcut(row,"→",()->special(KeyEvent.KEYCODE_DPAD_RIGHT));
            shortcut(row,"↵",()->type("\r"));
            shortcut(row,"Fn",()->{extra=true;shortcuts();});
            if(width()>=510)shortcut(row,"Del",()->special(KeyEvent.KEYCODE_FORWARD_DEL));
        }
    }
    private void shortcut(LinearLayout row,String label,Runnable action){
        int cells=width()>=510?10:9;
        int keyWidth=extra?44:Math.min(62,Math.max(31,(width()-12)/cells-4));
        TextView v=center(label,Math.min(14,keyWidth*.35f),600,PAPER);v.setBackground(fill(0xff182338,12));
        click(v,label,action);add(row,v,keyWidth,41);gap(row,4);
    }
    private void status(){
        if(state!=null)state.setText(ended?"已停止":paused?"已暂停":ready?"正在运行":"正在启动…");
    }
    private void menu(){
        if(ended){if(problem==null)finish();return;}
        if(leaving)return;
        leaving=true;boolean before=paused;paused=true;status();
        android.app.AlertDialog d=new android.app.AlertDialog.Builder(this)
            .setTitle(title).setItems(new String[]{before?"继续运行":"暂停运行","重新启动","关闭虚拟机"},(dlg,index)->{
                if(index==0){paused=!before;status();}
                if(index==1)stop(true);
                if(index==2)stop(false);
            }).setNegativeButton("取消",(dlg,i)->{paused=before;status();}).create();
        d.setOnCancelListener(dlg->{paused=before;status();});
        d.setOnDismissListener(dlg->leaving=false);
        d.show();
    }
    private void stop(boolean restart){
        quit=true;ended=true;
        if(restart){
            android.content.Intent again=getIntent();finish();startActivity(again);
        }else finish();
    }
    private void execute(){
        long handle=0;
        try{
            handle=Core.open(guest.dir.getPath(),guest.ram,guest.fromDisk,guest.params);
            Terminal serial=new Terminal();long next=0;int lastMode=-1;
            while(!quit){
                if(!foreground||paused){Thread.sleep(30);continue;}
                for(int i=0;i<128;i++){
                    Integer code=input.poll();if(code==null)break;
                    Core.key(handle,code>>8,code&255,true);
                    Core.key(handle,code>>8,code&255,false);
                }
                int result=Core.run(handle,guest.linux()?230000:45000);
                int mode=Core.display(handle);
                long now=SystemClock.uptimeMillis();
                if(!posted.get()&&(now>=next||lastMode!=mode||result>=2)){
                    next=now+(mode==2?16:32);lastMode=mode;
                    byte[] data=Core.frame(handle);
                    if(data!=null){
                        if(mode==1){
                            serial.receive(data);
                            if(serial.requestedCursor)for(char ch:serial.queryReply().toCharArray())Core.key(handle,0,ch,true);
                            data=serial.copy();
                        }
                        byte[] frame=data;
                        posted.set(true);
                        ui.post(()->{
                            if(!quit){display.render(mode,frame);if(!ready){ready=true;status();}}
                            posted.set(false);
                        });
                    }
                }
                if(result>=2){if(result==3)title="来宾请求重启";break;}
                if(result==1)Thread.sleep(15);
            }
        }catch(Exception e){problem=e.getMessage()==null?"无法启动镜像":e.getMessage();}
        finally{
            if(handle!=0)Core.close(handle);
            ended=true;
            ui.post(()->{
                if(quit||isFinishing()||isDestroyed())return;
                status();getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
                if(problem==null)finish();
                else new android.app.AlertDialog.Builder(this).setTitle("运行中断").setMessage(problem)
                    .setPositiveButton("返回",(d,i)->finish()).setOnCancelListener(d->finish()).show();
            });
        }
    }

    private void send(int scan,int ch){input.offer((scan<<8)|(ch&255));}
    @Override public void type(String value){
        final String plain="  1234567890-=\b\tqwertyuiop[]\r asdfghjkl;'\u0060 \\zxcvbnm,./";
        final String shift="  !@#$%^&*()_+\b\tQWERTYUIOP{}\r ASDFGHJKL:\"~ |ZXCVBNM<>?";
        for(int i=0;i<value.length()&&i<1000;i++){
            int ch=value.charAt(i);
            if(ch=='\n')ch='\r';
            if(ch>127){toast("当前来宾使用英文键盘");break;}
            int scan=ch==27?1:ch==32?57:plain.indexOf(ch);
            if(scan<0)scan=shift.indexOf(ch);
            if(ctrl){ch&=31;ctrl=false;shortcuts();}
            send(Math.max(0,scan),ch);
        }
    }
    private void nav(int scan,String sequence){
        if(guest.linux()&&!guest.fromDisk)type("\033["+sequence);else send(scan,0);
    }
    @Override public void special(int k){
        switch(k){
            case KeyEvent.KEYCODE_ENTER:case KeyEvent.KEYCODE_NUMPAD_ENTER:type("\r");break;
            case KeyEvent.KEYCODE_DEL:type("\b");break;case KeyEvent.KEYCODE_TAB:type("\t");break;
            case KeyEvent.KEYCODE_ESCAPE:type("\033");break;
            case KeyEvent.KEYCODE_DPAD_LEFT:nav(75,"D");break;case KeyEvent.KEYCODE_DPAD_RIGHT:nav(77,"C");break;
            case KeyEvent.KEYCODE_DPAD_UP:nav(72,"A");break;case KeyEvent.KEYCODE_DPAD_DOWN:nav(80,"B");break;
            case KeyEvent.KEYCODE_FORWARD_DEL:nav(83,"3~");break;
            case KeyEvent.KEYCODE_MOVE_HOME:nav(71,"H");break;case KeyEvent.KEYCODE_MOVE_END:nav(79,"F");break;
            case KeyEvent.KEYCODE_PAGE_UP:nav(73,"5~");break;case KeyEvent.KEYCODE_PAGE_DOWN:nav(81,"6~");break;
            default:
                if(k>=KeyEvent.KEYCODE_F1&&k<=KeyEvent.KEYCODE_F12){
                    int i=k-KeyEvent.KEYCODE_F1;
                    int[] keys={11,12,13,14,15,17,18,19,20,21,23,24};
                    nav(i<10?59+i:87+i-10,keys[i]+"~");
                }
        }
    }
}
