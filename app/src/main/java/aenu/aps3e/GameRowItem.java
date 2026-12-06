// SPDX-License-Identifier: WTFPL
package aenu.aps3e;

import android.content.Context;
import android.util.AttributeSet;
import android.view.ContextMenu;
import android.widget.AdapterView;
import android.widget.LinearLayout;

//横屏单行布局的游戏条目：伪装成 AdapterView 的 AdapterContextMenuInfo，
//让现有 onCreateContextMenu/onContextItemSelected 直接可用
public class GameRowItem extends LinearLayout {

    private final AdapterView.AdapterContextMenuInfo menu_info;

    public GameRowItem(Context context,AttributeSet attrs){
        super(context,attrs);
        menu_info=new AdapterView.AdapterContextMenuInfo(this,-1,-1);
    }

    void set_menu_position(int position){
        menu_info.position=position;
        menu_info.id=position;
    }

    @Override
    protected ContextMenu.ContextMenuInfo getContextMenuInfo(){
        return menu_info;
    }
}
