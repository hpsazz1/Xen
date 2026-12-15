'use strict';

// 执行生产页面内的真实函数；DOM只替身，不启动HTTP、浏览器或游戏输入。
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');
const html = fs.readFileSync(path.join(__dirname, '..', 'Xen', 'grenade_web', 'page.html'), 'utf8');
const script = html.match(/<script>([\s\S]*?)<\/script>/)?.[1];
assert.ok(script, '生产OBS菜单必须包含可执行脚本');
const nodes = new Map();
const node = () => ({dataset:{},classList:{toggle(){}},addEventListener(){},querySelectorAll(){return [];},
    replaceChildren(){},append(){},setAttribute(){},innerHTML:'',textContent:''});
const document = {hidden:false,getElementById(id){if(!nodes.has(id))nodes.set(id,node());return nodes.get(id);},
    addEventListener(){},createElement:node,createElementNS:node};
const context = {document,window:{addEventListener(){},scrollTo(){}},history:{replaceState(){},pushState(){}},
    location:{pathname:'/obs-menu'},performance:{now:()=>100},setTimeout:()=>0,clearTimeout(){},setInterval:()=>0,
    fetch:()=>new Promise(()=>{}),AbortController,AbortSignal,console};
vm.runInNewContext(script+'\nglobalThis.menu={state,title,station,target,planName,stationZh,targetZh,visiblePlans,groups,groupPlans,standingSource,sharedSpawn,setDebug,renderSpawnImage,nameFixKey,autoPick,planUsage,planStationDistance};',context);
const {state,title,station,target,planName,stationZh,targetZh,visiblePlans,groups,groupPlans,standingSource,sharedSpawn,setDebug,renderSpawnImage,nameFixKey,autoPick,planUsage,planStationDistance} = context.menu;
const plan = (id,name,map='de_mirage',team='T') => ({id,name,map,team});
const pin = (id,name,position,map='de_mirage',team='T') => ({...plan(id,name,map,team),anchor:{position,valid:true}});
const reset = (plans,mode='station',group=null,selected=null) => {
    state.plans=plans;state.map='de_mirage';state.team='T';state.deadline=10000;
    state.mode=mode;state.group=group;state.selected=selected;state.refs.clear();state.onlyCommon=true;
};
const standing = (id,marker=false) => state.refs.set(id,{standing_ready:true,revision:id,
    ...(marker?{standing_marker:{x:.2,y:.4,label:'T2'}}:{})});
let failures=0,checks=0;
const check = (name,run) => {++checks;try{run();}catch(error){++failures;console.error('[失败] '+name+': '+error.message);}};

check('手动方案按当前位置计算站位距离',()=>{
    const p=pin('a','T家右楼梯 拱门内侧烟',[1422.938,-248.031]);
    reset([p]);
    state.radar={valid:true,x:1298,y:-356};
    assert.ok(planStationDistance(p)>100);
    state.radar={valid:true,x:1422.9,y:-248.0};
    assert.ok(planStationDistance(p)<1);
});
check('自定义站位使用首个空白前的完整token',()=>{
    const p=plan('a','T垃圾桶左 快跳台烟 备用瞄角');
    assert.equal(station(p).key,'T垃圾桶左');assert.equal(station(p).label,'T垃圾桶左');
    assert.equal(target(p),'快跳台烟 备用瞄角');
});
check('已有地图前缀不进入站位名',()=>{
    for(const name of ['Mirage T垃圾桶左 快跳台烟','de_mirage T垃圾桶左 快跳台烟']){
        const p=plan('a',name);assert.equal(station(p).key,'T垃圾桶左');assert.equal(target(p),'快跳台烟');
    }
    assert.equal(target(plan('dust','Dust II T1 中门烟','de_dust2')),'中门烟');
});
check('无空白名称各自独立分组',()=>{
    assert.equal(station(plan('a','独立点位甲')).key,'独立点位甲');
    assert.equal(station(plan('b','独立点位乙')).key,'独立点位乙');
    assert.equal(target(plan('a','独立点位甲')),'独立点位甲');
});
check('按站位使用实际中文报点',()=>{
    const cases=[
        ['CT-A-Default Squeaky Smoke — From A Default','A默认'],
        ['CT-Box Start Molotov','CT箱'],
        ['CT-Heaven Squeaky Smoke — From Heaven','天堂'],
        ['CT-Outside-Main Silo HE','外场主'],
    ];
    for(const [name,label] of cases)assert.equal(stationZh({...plan('a',name,'de_nuke','CT'),name_zh:''}),label);
});
check('按落点使用源中文名并本地化报点',()=>{
    const targetOf=(name,name_zh)=>targetZh({...plan('a',name,'de_nuke','CT'),name_zh});
    assert.equal(targetOf('CT-Box Start Molotov','Nuke Start 燃烧弹（CT Box 投）'),'T家 燃烧弹（CT箱 投）');
    assert.equal(targetOf('CT-Box T Outside Molotov','Nuke T Outside 开局燃烧弹（CT Box 投）'),'T外场 开局燃烧弹（CT箱 投）');
    assert.equal(targetOf('CT-A-Default Squeaky Smoke — From A Default','Nuke Squeaky 烟雾弹（A Default 投）（原地投）'),'吱吱 烟雾弹（A默认 投）（原地投）');
    assert.equal(targetOf('CT-Heaven Squeaky Smoke — From Heaven','Nuke Squeaky 烟雾弹（Heaven 投）（跳投）'),'吱吱 烟雾弹（天堂 投）（跳投）');
    assert.equal(targetOf('CT-Outside-Main Silo HE','Nuke Silo 手雷（Outside (Main) 投）'),'筒仓 手雷（外场主 投）');
});
check('其他地图按站位使用中文报点',()=>{
    const cases=[
        ['T-A-Short A Boost Smoke','de_dust2','T','A小'],
        ['T-Behind-T-Spawn Flash','de_dust2','T','T家后'],
        ['T-Close-Mid-Doors Molotov','de_dust2','T','中门近点'],
        ['T-Long-Blue Smoke','de_dust2','T','A大蓝箱'],
        ['T-Near-Taxi Flash','de_dust2','T','出租车旁'],
        ['T-Spawn-12 Smoke','de_dust2','T','T家12'],
        ['T-Spawn-S15 Smoke','de_dust2','T','T家S15'],
        ['T-Xbox Smoke','de_dust2','T','XBOX'],
        ['CT-B-Apartments Smoke','de_mirage','CT','B二楼'],
        ['T-Banana Molotov','de_inferno','T','香蕉道'],
        ['T-Heaven Smoke','de_ancient','T','天堂'],
        ['T-Temple Smoke','de_anubis','T','神庙'],
        ['T-Truck Smoke','de_cache','T','卡车'],
        ['T-Behind-Truck Smoke','de_nuke','T','车后'],
    ];
    for(const [name,map,team,label] of cases)
        assert.equal(stationZh({...plan('a',name,map,team),name_zh:''}),label,name);
});
check('其他地图按落点使用中文报点并去掉源地图前缀',()=>{
    const targetOf=(name,name_zh,map,team='T')=>targetZh({...plan('a',name,map,team),name_zh});
    assert.equal(targetOf('T-A-Short A Boost Smoke','Dust 2 A Boost 过点烟雾弹（A Short 投）','de_dust2'),'A高台 过点烟雾弹（A小 投）');
    assert.equal(targetOf('T-Lower-Tunnels B Smoke','Dust 2 B 绕后烟雾弹（Upper Tunnels 投）','de_dust2'),'B包 绕后烟雾弹（上B洞 投）');
    assert.equal(targetOf('T-Spawn-12 Long Cross Smoke','Dust 2 Long Block Cross 烟雾弹（T Spawn 投）','de_dust2'),'A大封烟过点 烟雾弹（T家 投）');
    assert.equal(targetOf('T-A-Short Catwalk Smoke','Dust 2 A Boost 过点烟雾弹（Catwalk 投）','de_dust2'),'A高台 过点烟雾弹（猫道 投）');
    assert.equal(targetOf('Mirage B Site Smoke','Mirage B Site 烟雾弹（B Apartments 投）','de_mirage'),'B包点 烟雾弹（B二楼 投）');
    assert.equal(targetOf('Inferno Banana Smoke','Inferno Banana 烟雾弹（T Spawn 投）','de_inferno'),'香蕉道 烟雾弹（T家 投）');
    assert.equal(targetOf('Ancient B Site Smoke','Ancient B Site 烟雾弹（B Long 投）','de_ancient'),'B包点 烟雾弹（B大 投）');
    assert.equal(targetOf('Anubis A Main Smoke','Anubis A Main 烟雾弹（T Spawn 10 投）','de_anubis'),'A主道 烟雾弹（T家10 投）');
    assert.equal(targetOf('Cache B Site Smoke','Cache B Site 烟雾弹（T Spawn S11 投）','de_cache'),'B包点 烟雾弹（T家S11 投）');
    assert.equal(targetOf('Nuke Outside Smoke','Nuke Outside 烟雾弹（T Roof 投）','de_nuke'),'外场 烟雾弹（屋顶 投）');
    assert.equal(targetOf('Nuke Main Smoke','Nuke Outside 近点 Main 烟雾弹（T Spawn 投）','de_nuke'),'外场 近点 主厅 烟雾弹（T家 投）');
});
check('编号站位兼容原T和CT来源前缀',()=>{
    assert.equal(station(plan('a','Mirage T1 VIP烟 R2')).key,'T1');
    assert.equal(station(plan('a','Mirage T1 VIP烟 R2')).number,1);
    assert.equal(target(plan('a','Mirage T1 VIP烟 R2')),'VIP烟');
    assert.equal(station(plan('b','CT来源3号 楼梯烟')).key,'CT3');
    assert.equal(target(plan('b','CT来源3号 楼梯烟')),'楼梯烟');
});
check('空白后的英文及中文落点完整保留',()=>{
    const p=plan('a','T垃圾桶左\tFast Platform under smoke 长名称备用角');
    assert.equal(station(p).key,'T垃圾桶左');assert.equal(target(p),'Fast Platform under smoke 长名称备用角');
});
check('自定义站位不混进同一个其他组',()=>{
    reset([plan('a','T垃圾桶左 快跳台烟'),plan('b','T垃圾桶左 拱门烟'),
        plan('c','T垃圾桶右 快跳台烟'),plan('d','独立点位甲'),plan('e','独立点位乙')]);
    const values=groups();assert.equal(values.length,4);
    assert.equal(values.find(item=>item.key==='T垃圾桶左').plans.length,2);
});
check('按站位按setpos拆分，不按名称合并',()=>{
    const a=pin('a','T-A-Short A Boost Smoke',[489.97,1943.97,96.03]);
    const b=pin('b','T-A-Short Goose Molotov',[273.32,1737.22,79.56]);
    const c=pin('c','T-A-Short A Short Smoke',[489.95,1943.97,96.03]);
    reset([a,b,c]);
    const values=groups();
    assert.equal(values.length,2);
    const merged=values.find(item=>item.key==='490.0,1944.0,96.0');
    assert.ok(merged);assert.equal(merged.plans.length,2);
    assert.equal(merged.coordinate,'489.97, 1943.97, 96.03');
    const goose=values.find(item=>item.key==='273.3,1737.2,79.6');
    assert.ok(goose);assert.equal(goose.plans.length,1);
    assert.equal(goose.coordinate,'273.32, 1737.22, 79.56');
    state.nameFixes=new Map([[nameFixKey('de_mirage','T','station','490.0,1944.0,96.0'),{label:'A小箱子里侧'}]]);
    assert.equal(groups().find(item=>item.key==='490.0,1944.0,96.0').label,'A小箱子里侧');
    state.nameFixes=new Map();
});
check('雷达站位映射自动选瞄点',()=>{
    const a=pin('a','T-A-Short A Boost Smoke',[489.97,1943.97,96.03]);a.usage_count_3m=1;
    const b=pin('b','T-A-Short A Short Smoke',[489.95,1943.97,96.03]);b.usage_count_3m=999;
    const mapping={maps:{de_mirage:{T:{plans:{
        a:{utility:'smoke',radar_x:100,radar_y:100,yaw:80},
        b:{utility:'smoke',radar_x:100,radar_y:100,yaw:10},
        c:{utility:'flash',radar_x:100,radar_y:100,yaw:10}
    }}}}};
    const radar={valid:true,radar_x:100,radar_y:100,yaw_game:10};
    assert.equal(autoPick(radar,'smoke',[a,b],mapping,'de_mirage','T').id,'b');
    assert.equal(autoPick(radar,'flash',[a,b],mapping,'de_mirage','T').id,'b');
    assert.equal(autoPick({...radar,radar_x:120},'smoke',[a,b],mapping,'de_mirage','T'),null);
    const world={valid:true,x:489.95,y:1943.97,yaw_game:10};
    assert.equal(autoPick(world,'smoke',[a,b],mapping,'de_mirage','T').id,'b');
    assert.equal(autoPick({...world,x:1000},'smoke',[a,b],mapping,'de_mirage','T'),null);
    assert.equal(planUsage(a),1);assert.equal(planUsage(b),999);
});
check('按站位不能拿另一自定义站位图片',()=>{
    const a=plan('a','T垃圾桶左 快跳台烟'),b=plan('b','T垃圾桶右 拱门烟');
    reset([a,b],'station',station(a).key,'a');standing('b');assert.equal(standingSource(),null);
});
check('按落点优先已选方案的站位图',()=>{
    const a=plan('a','T垃圾桶左 快跳台烟'),b=plan('b','T垃圾桶右 快跳台烟');
    reset([b,a],'target',target(a),'a');assert.equal(groupPlans().length,2);
    standing('a');standing('b');assert.equal(standingSource().id,'a');
});
check('已选方案缺图时不能借另一站位图',()=>{
    const a=plan('a','T垃圾桶左 快跳台烟'),b=plan('b','T垃圾桶右 快跳台烟');
    reset([a,b],'target',target(a),'a');assert.equal(groupPlans().length,2);
    standing('b');assert.equal(standingSource(),null);
});
check('按落点未选站位时不任取多站位图片',()=>{
    const a=plan('a','T垃圾桶左 快跳台烟'),b=plan('b','T垃圾桶右 快跳台烟');
    reset([a,b],'target',target(a));assert.equal(groupPlans().length,2);
    standing('b');assert.equal(standingSource(),null);
});
check('仅一个站位的落点可以显示其自己的站位图',()=>{
    const a=plan('a','T垃圾桶左 快跳台烟');reset([a],'target',target(a));standing('a');
    assert.equal(standingSource().id,'a');
});
check('原Mirage T1到T5带编号共图仍可复用',()=>{
    const a=plan('a','T1 VIP烟'),b=plan('b','T2 过点烟');
    reset([a,b],'station','T1','a');standing('b',true);assert.equal(standingSource().id,'b');
    assert.equal(sharedSpawn(a),true);
});
check('普通站位和CT不能误入Mirage T出生点共图',()=>{
    const a=plan('a','T垃圾桶左 快跳台烟'),b=plan('b','T2 过点烟');
    reset([a,b],'station',station(a).key,'a');standing('b',true);assert.equal(standingSource(),null);
    state.team='CT';assert.equal(sharedSpawn(b),false);
});
check('调试菜单可独立开关且不改变主推荐模式',()=>{
    reset([plan('a','Mirage T1 VIP烟 R2')],'station','T1','a');
    const mode=state.mode,group=state.group;
    assert.equal(state.debugOpen,false);
    setDebug(true);assert.equal(state.debugOpen,true);
    setDebug(false);assert.equal(state.debugOpen,false);
    assert.equal(state.mode,mode);assert.equal(state.group,group);
});
check('Dust2出生点总图使用通用地图和阵营接口',()=>{
    state.map='de_dust2';state.team='T';state.group='T11';state.spawnImageFailed='';
    assert.equal(renderSpawnImage(node(),'T11'),true);
});
check('道具名称优先使用 json 中文 name',()=>{
    assert.equal(planName({...plan('a','Mirage T1 VIP烟'),name_zh:'Mirage A 默认烟'}),'Mirage A 默认烟');
    assert.equal(planName(plan('b','Mirage T2 过点烟')),'Mirage T2 过点烟');
});
check('默认隐藏 sybz=0，保留 sybz=1 与无字段现役方案',()=>{
    const a={...plan('a','Mirage T1 VIP烟'),sybz:1};
    const b={...plan('b','Mirage T2 过点烟'),sybz:0};
    const c=plan('c','Mirage T3 烟');
    reset([a,b,c]);
    assert.equal(state.onlyCommon,true);
    assert.deepEqual(visiblePlans().map(item=>item.id).sort(),['a','c']);
    state.onlyCommon=false;
    assert.equal(visiblePlans().length,3);
});
check('页面提供保留/移除/投掷不准确标记入口',()=>{
    for(const text of ['id="mark-bar"','data-mark="keep"','data-mark="remove"','data-mark="inaccurate"',
        '/marks.json','保留','移除','投掷不准确'])assert.ok(html.includes(text));
});
check('页面提供不采集的一键传送入口',()=>{
    assert.ok(html.includes('id="teleport-only"'));
    assert.ok(html.includes('一键传送</button>'));
});
check('验证页可记录中文名纠错并覆盖分组名',()=>{
    assert.ok(html.includes('id="name-fix-open"'));
    assert.ok(html.includes('id="name-fix-input"'));
    reset([plan('a','T垃圾桶左 快跳台烟'),plan('b','T垃圾桶右 拱门烟')]);
    state.nameFixes = new Map([[nameFixKey('de_mirage','T','station','T垃圾桶左'),{label:'测试纠错名'}]]);
    assert.equal(groups().find(group=>group.key==='T垃圾桶左').label,'测试纠错名');
    state.nameFixes = new Map();
});
if(failures){console.error(`OBS道具菜单真实JS专项失败：${failures}/${checks}`);process.exitCode=1;}
else console.log(`OBS道具菜单真实JS专项通过：${checks}/${checks}`);
