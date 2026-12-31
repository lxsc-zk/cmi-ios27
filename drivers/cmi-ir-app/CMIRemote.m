#import <UIKit/UIKit.h>
#include "IRProtocols.h"
#include <sys/sysctl.h>

static NSString * const kSavedRemotesKey = @"cmi_saved_remotes_v1";

static NSArray<NSDictionary *> *loadSavedRemotes(void) {
    NSArray *arr = [[NSUserDefaults standardUserDefaults] arrayForKey:kSavedRemotesKey];
    return [arr isKindOfClass:[NSArray class]] ? arr : @[];
}

static void saveRemotes(NSArray<NSDictionary *> *arr) {
    [[NSUserDefaults standardUserDefaults] setObject:arr forKey:kSavedRemotesKey];
    [[NSUserDefaults standardUserDefaults] synchronize];
}

static NSString *categoryTitle(IRCategory cat) {
    switch (cat) {
        case IR_CAT_AC:  return @"空调";
        case IR_CAT_TV:  return @"电视";
        case IR_CAT_BOX: return @"机顶盒 / 盒子";
        case IR_CAT_FAN: return @"电风扇";
    }
    return @"设备";
}

static UIButton *makeStyledBtn(NSString *title, UIColor *bg, id target, SEL sel, NSInteger tag) {
    UIButton *b = [UIButton buttonWithType:UIButtonTypeSystem];
    [b setTitle:title forState:UIControlStateNormal];
    [b setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
    b.titleLabel.font = [UIFont systemFontOfSize:16 weight:UIFontWeightSemibold];
    b.backgroundColor = bg;
    b.layer.cornerRadius = 14;
    b.tag = tag;
    [b addTarget:target action:sel forControlEvents:UIControlEventTouchUpInside];
    return b;
}

/* ==================== 1. REMOTE CONTROL PANEL ==================== */

@interface RemotePanelViewController : UIViewController
@property (nonatomic, strong) NSDictionary *remoteInfo;
@property (nonatomic, strong) UILabel *statusLabel;
@property (nonatomic, strong) UIView *ledDot;
@property (nonatomic, strong) UILabel *tempLabel;
@property (nonatomic, strong) UILabel *acSubLabel;
@property (nonatomic, assign) IRACState acState;
@property (nonatomic, strong) UIImpactFeedbackGenerator *haptic;
@end

@implementation RemotePanelViewController

- (void)viewDidLoad {
    [super viewDidLoad];
    self.view.backgroundColor = [UIColor systemBackgroundColor];
    self.title = self.remoteInfo[@"name"] ?: @"遥控器";
    self.haptic = [[UIImpactFeedbackGenerator alloc] initWithStyle:UIImpactFeedbackStyleMedium];

    IRACState st = { .power = 1, .mode = 1, .temp = 25, .fan = 0, .swing = 1 };
    self.acState = st;

    const IRBrand *brand = NULL;
    const IRScheme *scheme = ir_find_scheme([self.remoteInfo[@"brandId"] UTF8String],
                                            [self.remoteInfo[@"schemeId"] UTF8String], &brand);
    if (!scheme || !brand) return;

    CGFloat w = self.view.bounds.size.width;
    CGFloat topY = 104;

    self.ledDot = [[UIView alloc] initWithFrame:CGRectMake(w - 34, topY + 4, 12, 12)];
    self.ledDot.layer.cornerRadius = 6;
    self.ledDot.backgroundColor = [UIColor systemGray4Color];
    [self.view addSubview:self.ledDot];

    self.statusLabel = [[UILabel alloc] initWithFrame:CGRectMake(20, topY, w - 60, 22)];
    self.statusLabel.font = [UIFont monospacedSystemFontOfSize:12 weight:UIFontWeightRegular];
    self.statusLabel.textColor = [UIColor secondaryLabelColor];
    self.statusLabel.text = [NSString stringWithFormat:@"%s · %s", brand->name, scheme->label];
    [self.view addSubview:self.statusLabel];

    CGRect area = CGRectMake(20, topY + 34, w - 40, self.view.bounds.size.height - topY - 60);
    if (brand->category == IR_CAT_AC) {
        [self buildACUI:area];
    } else if (brand->category == IR_CAT_FAN) {
        [self buildFanUI:area];
    } else {
        [self buildTVUI:area];
    }
}

- (void)flash:(BOOL)ok msg:(NSString *)msg {
    [self.haptic impactOccurred];
    self.statusLabel.text = msg;
    self.ledDot.backgroundColor = ok ? [UIColor systemPurpleColor] : [UIColor systemRedColor];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.22 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
        self.ledDot.backgroundColor = [UIColor systemGray4Color];
    });
}

- (void)buildACUI:(CGRect)f {
    CGFloat w = f.size.width;
    UIView *card = [[UIView alloc] initWithFrame:CGRectMake(f.origin.x, f.origin.y, w, 152)];
    card.backgroundColor = [UIColor secondarySystemBackgroundColor];
    card.layer.cornerRadius = 22;

    self.tempLabel = [[UILabel alloc] initWithFrame:CGRectMake(16, 18, w - 32, 76)];
    self.tempLabel.font = [UIFont systemFontOfSize:62 weight:UIFontWeightThin];
    self.tempLabel.textAlignment = NSTextAlignmentCenter;
    [card addSubview:self.tempLabel];

    self.acSubLabel = [[UILabel alloc] initWithFrame:CGRectMake(16, 102, w - 32, 28)];
    self.acSubLabel.font = [UIFont systemFontOfSize:15 weight:UIFontWeightMedium];
    self.acSubLabel.textColor = [UIColor secondaryLabelColor];
    self.acSubLabel.textAlignment = NSTextAlignmentCenter;
    [card addSubview:self.acSubLabel];
    [self.view addSubview:card];

    CGFloat y = f.origin.y + 172;
    CGFloat bw = (w - 14) / 2.0;

    UIButton *pwr = makeStyledBtn(@"开关", [UIColor systemRedColor], self, @selector(acTap:), 1);
    pwr.frame = CGRectMake(f.origin.x, y, w, 56);
    [self.view addSubview:pwr];

    UIButton *tDn = makeStyledBtn(@"温度 -", [UIColor systemBlueColor], self, @selector(acTap:), 2);
    tDn.frame = CGRectMake(f.origin.x, y + 70, bw, 56);
    UIButton *tUp = makeStyledBtn(@"温度 +", [UIColor systemOrangeColor], self, @selector(acTap:), 3);
    tUp.frame = CGRectMake(f.origin.x + bw + 14, y + 70, bw, 56);
    [self.view addSubview:tDn]; [self.view addSubview:tUp];

    UIButton *modeB = makeStyledBtn(@"模式", [UIColor systemTealColor], self, @selector(acTap:), 4);
    modeB.frame = CGRectMake(f.origin.x, y + 140, bw, 56);
    UIButton *fanB = makeStyledBtn(@"风速", [UIColor systemIndigoColor], self, @selector(acTap:), 5);
    fanB.frame = CGRectMake(f.origin.x + bw + 14, y + 140, bw, 56);
    [self.view addSubview:modeB]; [self.view addSubview:fanB];

    UIButton *swgB = makeStyledBtn(@"扫风开 / 关", [UIColor systemPurpleColor], self, @selector(acTap:), 6);
    swgB.frame = CGRectMake(f.origin.x, y + 210, w, 52);
    [self.view addSubview:swgB];

    [self refreshACLabel];
}

- (void)refreshACLabel {
    NSArray *modes = @[@"自动", @"制冷", @"除湿", @"送风", @"制热"];
    NSArray *fans  = @[@"自动风", @"低风", @"中风", @"高风"];
    self.tempLabel.text = self.acState.power ? [NSString stringWithFormat:@"%d°C", self.acState.temp] : @"已关机";
    self.acSubLabel.text = [NSString stringWithFormat:@"%@ · %@ · 扫风%@",
                            modes[self.acState.mode % 5], fans[self.acState.fan % 4],
                            self.acState.swing ? @"开" : @"关"];
}

- (void)acTap:(UIButton *)btn {
    IRACState s = self.acState;
    if (btn.tag == 1) s.power = !s.power;
    else if (btn.tag == 2) { s.power = 1; if (s.temp > 16) s.temp--; }
    else if (btn.tag == 3) { s.power = 1; if (s.temp < 30) s.temp++; }
    else if (btn.tag == 4) { s.power = 1; s.mode = (s.mode + 1) % 5; }
    else if (btn.tag == 5) { s.power = 1; s.fan  = (s.fan + 1) % 4; }
    else if (btn.tag == 6) { s.power = 1; s.swing = !s.swing; }
    self.acState = s;
    [self refreshACLabel];

    const IRScheme *scheme = ir_find_scheme([self.remoteInfo[@"brandId"] UTF8String],
                                            [self.remoteInfo[@"schemeId"] UTF8String], NULL);
    if (!scheme) return;
    uint32_t pulses[1024];
    size_t n = ir_encode_ac(scheme, &s, pulses, 1024);
    int err = 0;
    int rc = ir_transmit(scheme->freq_hz, 39, pulses, n, &err);
    [self flash:(rc == 0) msg:rc == 0 ? [NSString stringWithFormat:@"已发送 · %@ (%zu 脉冲)", self.tempLabel.text, n]
                                      : [NSString stringWithFormat:@"发射失败 errno=%d", err]];
}

- (void)buildTVUI:(CGRect)f {
    CGFloat w = f.size.width;
    CGFloat bw = (w - 24) / 3.0;
    NSArray *rows = @[
        @[@[@"电源", @(IR_KEY_POWER)],   @[@"静音", @(IR_KEY_MUTE)],    @[@"信号源", @(IR_KEY_SOURCE)]],
        @[@[@"音量 +", @(IR_KEY_VOL_UP)],@[@"上", @(IR_KEY_UP)],        @[@"频道 +", @(IR_KEY_CH_UP)]],
        @[@[@"左", @(IR_KEY_LEFT)],      @[@"确认", @(IR_KEY_OK)],      @[@"右", @(IR_KEY_RIGHT)]],
        @[@[@"音量 -", @(IR_KEY_VOL_DOWN)],@[@"下", @(IR_KEY_DOWN)],    @[@"频道 -", @(IR_KEY_CH_DOWN)]],
        @[@[@"返回", @(IR_KEY_BACK)],    @[@"主页", @(IR_KEY_HOME)],    @[@"菜单", @(IR_KEY_MENU)]],
    ];
    for (NSInteger r = 0; r < (NSInteger)rows.count; r++) {
        for (NSInteger c = 0; c < 3; c++) {
            NSArray *it = rows[r][c];
            UIColor *bg = (r == 0 && c == 0) ? [UIColor systemRedColor]
                        : (r == 2 && c == 1) ? [UIColor systemIndigoColor]
                        : [UIColor systemBlueColor];
            UIButton *b = makeStyledBtn(it[0], bg, self, @selector(keyTap:), [it[1] integerValue]);
            b.frame = CGRectMake(f.origin.x + c * (bw + 12), f.origin.y + r * 68, bw, 54);
            [self.view addSubview:b];
        }
    }
}

- (void)buildFanUI:(CGRect)f {
    CGFloat w = f.size.width;
    CGFloat bw = (w - 14) / 2.0;
    UIButton *pwr = makeStyledBtn(@"开关", [UIColor systemRedColor], self, @selector(keyTap:), IR_KEY_POWER);
    pwr.frame = CGRectMake(f.origin.x, f.origin.y + 10, w, 60);
    [self.view addSubview:pwr];
    NSArray *items = @[
        @[@"风速", @(IR_KEY_FAN_SPEED), [UIColor systemBlueColor]],
        @[@"摇头", @(IR_KEY_FAN_SWING), [UIColor systemTealColor]],
        @[@"风类", @(IR_KEY_FAN_MODE),  [UIColor systemIndigoColor]],
        @[@"定时", @(IR_KEY_FAN_TIMER), [UIColor systemOrangeColor]],
    ];
    for (NSInteger i = 0; i < 4; i++) {
        UIButton *b = makeStyledBtn(items[i][0], items[i][2], self, @selector(keyTap:), [items[i][1] integerValue]);
        b.frame = CGRectMake(f.origin.x + (i % 2) * (bw + 14), f.origin.y + 88 + (i / 2) * 72, bw, 58);
        [self.view addSubview:b];
    }
}

- (void)keyTap:(UIButton *)btn {
    const IRScheme *scheme = ir_find_scheme([self.remoteInfo[@"brandId"] UTF8String],
                                            [self.remoteInfo[@"schemeId"] UTF8String], NULL);
    if (!scheme) return;
    uint32_t pulses[512];
    size_t n = ir_encode_key(scheme, (IRKeyCode)btn.tag, pulses, 512);
    if (n == 0) {
        [self flash:NO msg:@"当前方案未定义此按键"];
        return;
    }
    int err = 0;
    int rc = ir_transmit(scheme->freq_hz, 39, pulses, n, &err);
    [self flash:(rc == 0) msg:rc == 0 ? [NSString stringWithFormat:@"已发射 [%@]", btn.currentTitle]
                                      : [NSString stringWithFormat:@"发射失败 errno=%d", err]];
}

@end

/* ==================== 2. PAIRING WIZARD (MI-REMOTE STYLE) ==================== */

@interface PairingViewController : UIViewController
@property (nonatomic, assign) const IRBrand *brand;
@property (nonatomic, assign) size_t schemeIdx;
@property (nonatomic, strong) UILabel *progressLabel;
@property (nonatomic, strong) UILabel *schemeLabel;
@property (nonatomic, strong) UILabel *hintLabel;
@property (nonatomic, strong) UIButton *testPowerBtn;
@property (nonatomic, strong) UIButton *testSecondBtn;
@property (nonatomic, assign) int acToggle;
@property (nonatomic, strong) UIImpactFeedbackGenerator *haptic;
@end

@implementation PairingViewController

- (void)viewDidLoad {
    [super viewDidLoad];
    self.view.backgroundColor = [UIColor systemBackgroundColor];
    self.title = [NSString stringWithFormat:@"配对 %s", self.brand->name];
    self.haptic = [[UIImpactFeedbackGenerator alloc] initWithStyle:UIImpactFeedbackStyleHeavy];
    self.acToggle = 1;

    CGFloat w = self.view.bounds.size.width;
    self.progressLabel = [[UILabel alloc] initWithFrame:CGRectMake(20, 114, w - 40, 28)];
    self.progressLabel.font = [UIFont systemFontOfSize:20 weight:UIFontWeightBold];
    self.progressLabel.textAlignment = NSTextAlignmentCenter;
    [self.view addSubview:self.progressLabel];

    self.schemeLabel = [[UILabel alloc] initWithFrame:CGRectMake(20, 148, w - 40, 24)];
    self.schemeLabel.font = [UIFont systemFontOfSize:15 weight:UIFontWeightMedium];
    self.schemeLabel.textColor = [UIColor secondaryLabelColor];
    self.schemeLabel.textAlignment = NSTextAlignmentCenter;
    [self.view addSubview:self.schemeLabel];

    self.hintLabel = [[UILabel alloc] initWithFrame:CGRectMake(24, 184, w - 48, 46)];
    self.hintLabel.font = [UIFont systemFontOfSize:14];
    self.hintLabel.textColor = [UIColor tertiaryLabelColor];
    self.hintLabel.textAlignment = NSTextAlignmentCenter;
    self.hintLabel.numberOfLines = 2;
    self.hintLabel.text = @"请将手机顶部对准家电，点击下方按钮测试。\n如设备「滴」一声或开关动作，即表示匹配成功。";
    [self.view addSubview:self.hintLabel];

    /* Big circular power test button */
    self.testPowerBtn = [UIButton buttonWithType:UIButtonTypeSystem];
    self.testPowerBtn.frame = CGRectMake((w - 160) / 2.0, 256, 160, 160);
    self.testPowerBtn.backgroundColor = [UIColor systemBlueColor];
    [self.testPowerBtn setTitle:@"测试开关" forState:UIControlStateNormal];
    [self.testPowerBtn setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
    self.testPowerBtn.titleLabel.font = [UIFont systemFontOfSize:22 weight:UIFontWeightBold];
    self.testPowerBtn.layer.cornerRadius = 80;
    [self.testPowerBtn addTarget:self action:@selector(testPower) forControlEvents:UIControlEventTouchUpInside];
    [self.view addSubview:self.testPowerBtn];

    NSString *secTitle = (self.brand->category == IR_CAT_AC) ? @"二次验证：调温 25°C"
                       : (self.brand->category == IR_CAT_FAN) ? @"二次验证：调风速"
                       : @"二次验证：音量 +";
    self.testSecondBtn = makeStyledBtn(secTitle, [UIColor systemTealColor], self, @selector(testSecond), 0);
    self.testSecondBtn.frame = CGRectMake(40, 444, w - 80, 48);
    [self.view addSubview:self.testSecondBtn];

    CGFloat bottomY = self.view.bounds.size.height - 130;
    CGFloat bw = (w - 52) / 2.0;
    UIButton *noBtn = makeStyledBtn(@"无响应 · 下一套", [UIColor systemGrayColor], self, @selector(nextScheme), 0);
    noBtn.frame = CGRectMake(20, bottomY, bw, 54);
    UIButton *yesBtn = makeStyledBtn(@"有响应 · 保存", [UIColor systemGreenColor], self, @selector(saveMatched), 0);
    yesBtn.frame = CGRectMake(32 + bw, bottomY, bw, 54);
    [self.view addSubview:noBtn];
    [self.view addSubview:yesBtn];

    [self updateUI];
}

- (void)updateUI {
    const IRScheme *sc = &self.brand->schemes[self.schemeIdx];
    self.progressLabel.text = [NSString stringWithFormat:@"方案 %zu / %zu", self.schemeIdx + 1, self.brand->scheme_count];
    self.schemeLabel.text = [NSString stringWithUTF8String:sc->label];
}

- (void)testPower {
    [self.haptic impactOccurred];
    const IRScheme *sc = &self.brand->schemes[self.schemeIdx];
    uint32_t pulses[1024];
    size_t n = 0;
    if (self.brand->category == IR_CAT_AC) {
        IRACState st = { .power = self.acToggle, .mode = 1, .temp = 25, .fan = 0, .swing = 1 };
        self.acToggle = !self.acToggle;
        n = ir_encode_ac(sc, &st, pulses, 1024);
    } else {
        n = ir_encode_key(sc, IR_KEY_POWER, pulses, 1024);
    }
    int err = 0;
    int rc = ir_transmit(sc->freq_hz, 39, pulses, n, &err);
    self.hintLabel.text = (rc == 0)
        ? [NSString stringWithFormat:@"已发射 [%s] 开关测试 (%zu 脉冲)，请观察设备是否响应", sc->label, n]
        : [NSString stringWithFormat:@"发射失败 errno=%d", err];
}

- (void)testSecond {
    [self.haptic impactOccurred];
    const IRScheme *sc = &self.brand->schemes[self.schemeIdx];
    uint32_t pulses[1024];
    size_t n = 0;
    if (self.brand->category == IR_CAT_AC) {
        IRACState st = { .power = 1, .mode = 1, .temp = 25, .fan = 0, .swing = 1 };
        n = ir_encode_ac(sc, &st, pulses, 1024);
    } else if (self.brand->category == IR_CAT_FAN) {
        n = ir_encode_key(sc, IR_KEY_FAN_SPEED, pulses, 1024);
    } else {
        n = ir_encode_key(sc, IR_KEY_VOL_UP, pulses, 1024);
    }
    int err = 0;
    int rc = ir_transmit(sc->freq_hz, 39, pulses, n, &err);
    self.hintLabel.text = (rc == 0) ? @"已发射二次验证信号，若设备响应即可点击「有响应 · 保存」"
                                    : [NSString stringWithFormat:@"发射失败 errno=%d", err];
}

- (void)nextScheme {
    self.schemeIdx = (self.schemeIdx + 1) % self.brand->scheme_count;
    self.acToggle = 1;
    [self updateUI];
    self.hintLabel.text = @"已切换到下一套方案，请再次点击「测试开关」";
}

- (void)saveMatched {
    const IRScheme *sc = &self.brand->schemes[self.schemeIdx];
    NSString *defName = [NSString stringWithFormat:@"%s %@", self.brand->name, categoryTitle(self.brand->category)];
    UIAlertController *ac = [UIAlertController alertControllerWithTitle:@"保存遥控器"
                                                                message:@"可自定义房间或设备名称"
                                                         preferredStyle:UIAlertControllerStyleAlert];
    [ac addTextFieldWithConfigurationHandler:^(UITextField *tf) {
        tf.text = defName;
    }];
    [ac addAction:[UIAlertAction actionWithTitle:@"取消" style:UIAlertActionStyleCancel handler:nil]];
    [ac addAction:[UIAlertAction actionWithTitle:@"保存" style:UIAlertActionStyleDefault handler:^(UIAlertAction *a) {
        NSString *name = ac.textFields.firstObject.text;
        if (name.length == 0) name = defName;
        NSDictionary *rec = @{
            @"id": [[NSUUID UUID] UUIDString],
            @"name": name,
            @"brandId": [NSString stringWithUTF8String:self.brand->brand_id],
            @"brandName": [NSString stringWithUTF8String:self.brand->name],
            @"schemeId": [NSString stringWithUTF8String:sc->scheme_id],
            @"schemeLabel": [NSString stringWithUTF8String:sc->label],
            @"category": @(self.brand->category),
        };
        NSMutableArray *list = [loadSavedRemotes() mutableCopy];
        [list insertObject:rec atIndex:0];
        saveRemotes(list);

        RemotePanelViewController *panel = [RemotePanelViewController new];
        panel.remoteInfo = rec;
        NSMutableArray *stack = [NSMutableArray arrayWithObject:self.navigationController.viewControllers.firstObject];
        [stack addObject:panel];
        [self.navigationController setViewControllers:stack animated:YES];
    }]];
    [self presentViewController:ac animated:YES completion:nil];
}

@end

/* ==================== 3. BRAND LIST (WITH SEARCH) ==================== */

@interface BrandListViewController : UITableViewController <UISearchResultsUpdating>
@property (nonatomic, assign) IRCategory category;
@property (nonatomic, strong) NSArray<NSValue *> *allBrands;
@property (nonatomic, strong) NSArray<NSValue *> *filteredBrands;
@property (nonatomic, strong) UISearchController *searchController;
@end

@implementation BrandListViewController

- (void)viewDidLoad {
    [super viewDidLoad];
    self.title = [NSString stringWithFormat:@"选择%@品牌", categoryTitle(self.category)];
    size_t total = 0;
    const IRBrand *brands = ir_get_brands(&total);
    NSMutableArray *arr = [NSMutableArray array];
    for (size_t i = 0; i < total; i++) {
        if (brands[i].category == self.category)
            [arr addObject:[NSValue valueWithPointer:&brands[i]]];
    }
    self.allBrands = arr;
    self.filteredBrands = arr;

    self.searchController = [[UISearchController alloc] initWithSearchResultsController:nil];
    self.searchController.searchResultsUpdater = self;
    self.searchController.obscuresBackgroundDuringPresentation = NO;
    self.searchController.searchBar.placeholder = @"搜索品牌（如 TCL / 格力 / 美的 / 索尼）";
    self.navigationItem.searchController = self.searchController;
    self.definesPresentationContext = YES;
}

- (void)updateSearchResultsForSearchController:(UISearchController *)sc {
    NSString *q = [sc.searchBar.text lowercaseString];
    if (q.length == 0) {
        self.filteredBrands = self.allBrands;
    } else {
        NSMutableArray *res = [NSMutableArray array];
        for (NSValue *v in self.allBrands) {
            const IRBrand *b = (const IRBrand *)v.pointerValue;
            NSString *hay = [[NSString stringWithFormat:@"%s %s", b->name, b->search_tags] lowercaseString];
            if ([hay containsString:q]) [res addObject:v];
        }
        self.filteredBrands = res;
    }
    [self.tableView reloadData];
}

- (NSInteger)tableView:(UITableView *)tv numberOfRowsInSection:(NSInteger)s {
    return (NSInteger)self.filteredBrands.count;
}

- (UITableViewCell *)tableView:(UITableView *)tv cellForRowAtIndexPath:(NSIndexPath *)ip {
    UITableViewCell *cell = [tv dequeueReusableCellWithIdentifier:@"b"];
    if (!cell) cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleValue1 reuseIdentifier:@"b"];
    const IRBrand *b = (const IRBrand *)self.filteredBrands[ip.row].pointerValue;
    cell.textLabel.text = [NSString stringWithUTF8String:b->name];
    cell.detailTextLabel.text = [NSString stringWithFormat:@"%zu 套方案", b->scheme_count];
    cell.accessoryType = UITableViewCellAccessoryDisclosureIndicator;
    return cell;
}

- (void)tableView:(UITableView *)tv didSelectRowAtIndexPath:(NSIndexPath *)ip {
    [tv deselectRowAtIndexPath:ip animated:YES];
    const IRBrand *b = (const IRBrand *)self.filteredBrands[ip.row].pointerValue;
    PairingViewController *vc = [PairingViewController new];
    vc.brand = b;
    [self.navigationController pushViewController:vc animated:YES];
}

@end

/* ==================== 4. CATEGORY PICKER ==================== */

@interface CategoryPickerViewController : UITableViewController
@end

@implementation CategoryPickerViewController

- (void)viewDidLoad {
    [super viewDidLoad];
    self.title = @"添加遥控器";
}

- (NSInteger)tableView:(UITableView *)tv numberOfRowsInSection:(NSInteger)s { return 4; }

- (CGFloat)tableView:(UITableView *)tv heightForRowAtIndexPath:(NSIndexPath *)ip { return 68; }

- (UITableViewCell *)tableView:(UITableView *)tv cellForRowAtIndexPath:(NSIndexPath *)ip {
    UITableViewCell *cell = [tv dequeueReusableCellWithIdentifier:@"c"];
    if (!cell) cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleSubtitle reuseIdentifier:@"c"];
    NSArray *titles = @[@"空调", @"电视", @"机顶盒 / 智能盒子", @"电风扇"];
    NSArray *subs   = @[@"20 个主流品牌 · TCL / 格力 / 美的 / 海尔 / 奥克斯 / 大金 / 三菱...",
                        @"12 个主流品牌 · 小米 / 海信 / TCL / 创维 / 索尼 / 三星 / LG...",
                        @"运营商 IPTV / 小米盒子 / 通用安卓盒子",
                        @"美的 / 格力 / 艾美特风扇"];
    cell.textLabel.text = titles[ip.row];
    cell.textLabel.font = [UIFont systemFontOfSize:18 weight:UIFontWeightSemibold];
    cell.detailTextLabel.text = subs[ip.row];
    cell.detailTextLabel.textColor = [UIColor secondaryLabelColor];
    cell.accessoryType = UITableViewCellAccessoryDisclosureIndicator;
    return cell;
}

- (void)tableView:(UITableView *)tv didSelectRowAtIndexPath:(NSIndexPath *)ip {
    [tv deselectRowAtIndexPath:ip animated:YES];
    BrandListViewController *vc = [BrandListViewController new];
    vc.category = (IRCategory)ip.row;
    [self.navigationController pushViewController:vc animated:YES];
}

@end

/* ==================== 5. DIAGNOSTIC / CUSTOM NEC TOOL ==================== */

@interface DiagViewController : UIViewController
@property (nonatomic, strong) UILabel *hwLabel;
@property (nonatomic, strong) UITextField *addrField;
@property (nonatomic, strong) UITextField *cmdField;
@end

@implementation DiagViewController
- (void)viewDidLoad {
    [super viewDidLoad];
    self.view.backgroundColor = [UIColor systemBackgroundColor];
    self.title = @"红外测试 / 自定义";
    CGFloat w = self.view.bounds.size.width;

    self.hwLabel = [[UILabel alloc] initWithFrame:CGRectMake(20, 110, w - 40, 60)];
    self.hwLabel.font = [UIFont monospacedSystemFontOfSize:12 weight:UIFontWeightRegular];
    self.hwLabel.numberOfLines = 3;
    self.hwLabel.textColor = [UIColor secondaryLabelColor];
    [self.view addSubview:self.hwLabel];
    [self refreshInfo];

    UIButton *burst = makeStyledBtn(@"连发 10 帧 38kHz 脉冲 (相机可见紫光)", [UIColor systemPurpleColor], self, @selector(doBurst), 0);
    burst.frame = CGRectMake(20, 184, w - 40, 54);
    [self.view addSubview:burst];

    self.addrField = [[UITextField alloc] initWithFrame:CGRectMake(20, 260, (w - 56) / 2, 46)];
    self.addrField.borderStyle = UITextBorderStyleRoundedRect;
    self.addrField.placeholder = @"NEC Addr (Hex)";
    self.addrField.text = @"00";
    [self.view addSubview:self.addrField];

    self.cmdField = [[UITextField alloc] initWithFrame:CGRectMake(36 + (w - 56) / 2, 260, (w - 56) / 2, 46)];
    self.cmdField.borderStyle = UITextBorderStyleRoundedRect;
    self.cmdField.placeholder = @"NEC Cmd (Hex)";
    self.cmdField.text = @"45";
    [self.view addSubview:self.cmdField];

    UIButton *sendB = makeStyledBtn(@"发送自定义 NEC 码", [UIColor systemGreenColor], self, @selector(doNec), 0);
    sendB.frame = CGRectMake(20, 322, w - 40, 52);
    [self.view addSubview:sendB];
}

- (void)refreshInfo {
    char buf[256] = {0}; size_t len = sizeof(buf) - 1;
    if (sysctlbyname("hw.cmi_ir_info", buf, &len, NULL, 0) == 0)
        self.hwLabel.text = [NSString stringWithUTF8String:buf];
}

- (void)doBurst {
    uint32_t pulses[128];
    size_t n = ir_encode_nec_raw(0x00, 0x45, pulses);
    for (int i = 0; i < 10; i++) ir_transmit(38000, 39, pulses, n, NULL);
    [self refreshInfo];
}

- (void)doNec {
    [self.view endEditing:YES];
    unsigned a = 0, c = 0;
    sscanf(self.addrField.text.UTF8String, "%x", &a);
    sscanf(self.cmdField.text.UTF8String, "%x", &c);
    uint32_t pulses[128];
    size_t n = ir_encode_nec_raw((uint8_t)a, (uint8_t)c, pulses);
    ir_transmit(38000, 39, pulses, n, NULL);
    [self refreshInfo];
}
@end

/* ==================== 6. HOME: MY REMOTES ==================== */

@interface HomeViewController : UITableViewController
@property (nonatomic, strong) NSMutableArray<NSDictionary *> *remotes;
@end

@implementation HomeViewController

- (void)viewDidLoad {
    [super viewDidLoad];
    self.title = @"万能遥控";
    self.navigationController.navigationBar.prefersLargeTitles = YES;
    self.navigationItem.rightBarButtonItem = [[UIBarButtonItem alloc] initWithBarButtonSystemItem:UIBarButtonSystemItemAdd
                                                                                           target:self action:@selector(addRemote)];
    self.navigationItem.leftBarButtonItem = [[UIBarButtonItem alloc] initWithTitle:@"测试"
                                                                             style:UIBarButtonItemStylePlain
                                                                            target:self action:@selector(openDiag)];
}

- (void)viewWillAppear:(BOOL)animated {
    [super viewWillAppear:animated];
    self.remotes = [loadSavedRemotes() mutableCopy];
    [self.tableView reloadData];
}

- (void)addRemote {
    [self.navigationController pushViewController:[CategoryPickerViewController new] animated:YES];
}

- (void)openDiag {
    [self.navigationController pushViewController:[DiagViewController new] animated:YES];
}

- (NSInteger)tableView:(UITableView *)tv numberOfRowsInSection:(NSInteger)s {
    return (NSInteger)self.remotes.count + (self.remotes.count == 0 ? 1 : 0);
}

- (CGFloat)tableView:(UITableView *)tv heightForRowAtIndexPath:(NSIndexPath *)ip {
    return self.remotes.count == 0 ? 100 : 72;
}

- (UITableViewCell *)tableView:(UITableView *)tv cellForRowAtIndexPath:(NSIndexPath *)ip {
    if (self.remotes.count == 0) {
        UITableViewCell *cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleSubtitle reuseIdentifier:nil];
        cell.textLabel.text = @"点击添加第一个红外遥控器";
        cell.textLabel.font = [UIFont systemFontOfSize:18 weight:UIFontWeightSemibold];
        cell.textLabel.textColor = [UIColor systemBlueColor];
        cell.detailTextLabel.text = @"支持 38+ 主流品牌空调、电视、机顶盒与风扇，内置多方案逐一配对";
        cell.detailTextLabel.numberOfLines = 2;
        cell.accessoryType = UITableViewCellAccessoryDisclosureIndicator;
        return cell;
    }
    UITableViewCell *cell = [tv dequeueReusableCellWithIdentifier:@"r"];
    if (!cell) cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleSubtitle reuseIdentifier:@"r"];
    NSDictionary *rec = self.remotes[ip.row];
    cell.textLabel.text = rec[@"name"];
    cell.textLabel.font = [UIFont systemFontOfSize:18 weight:UIFontWeightSemibold];
    cell.detailTextLabel.text = [NSString stringWithFormat:@"%@ · %@", rec[@"brandName"], rec[@"schemeLabel"]];
    cell.detailTextLabel.textColor = [UIColor secondaryLabelColor];
    cell.accessoryType = UITableViewCellAccessoryDisclosureIndicator;
    return cell;
}

- (void)tableView:(UITableView *)tv didSelectRowAtIndexPath:(NSIndexPath *)ip {
    [tv deselectRowAtIndexPath:ip animated:YES];
    if (self.remotes.count == 0) {
        [self addRemote];
        return;
    }
    RemotePanelViewController *vc = [RemotePanelViewController new];
    vc.remoteInfo = self.remotes[ip.row];
    [self.navigationController pushViewController:vc animated:YES];
}

- (BOOL)tableView:(UITableView *)tv canEditRowAtIndexPath:(NSIndexPath *)ip {
    return self.remotes.count > 0;
}

- (void)tableView:(UITableView *)tv commitEditingStyle:(UITableViewCellEditingStyle)style forRowAtIndexPath:(NSIndexPath *)ip {
    if (style == UITableViewCellEditingStyleDelete) {
        [self.remotes removeObjectAtIndex:ip.row];
        saveRemotes(self.remotes);
        [tv reloadData];
    }
}

@end

@interface AppDelegate : UIResponder <UIApplicationDelegate>
@property (nonatomic, strong) UIWindow *window;
@end

@implementation AppDelegate
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)launchOptions {
    self.window = [[UIWindow alloc] initWithFrame:[UIScreen mainScreen].bounds];
    UINavigationController *nav = [[UINavigationController alloc] initWithRootViewController:[HomeViewController new]];
    self.window.rootViewController = nav;
    [self.window makeKeyAndVisible];
    return YES;
}
@end

int main(int argc, char *argv[]) {
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, NSStringFromClass([AppDelegate class]));
    }
}
