# ON CPU TIME分析

用perf抓取当前系统的ON CPU Time数据，并且生成火焰图。



## 1、先切换为管理员账号，方便后续操作

```shell
sudo su root
```

随后，终端会提示您输入`root`用户密码。

如果没有创建`root`用户，则在后续操作中，如果执行命令后，提示`无权限`时，请在前面加上，可能要输入密码：

```shell
sudo 
```

## 2、安装perf采样工具

```shell
yum install perf
```

![image-20231127134949724](image-20231127134949724.png)

等待几分钟，当出现 “完毕！”时，即表示安装完成

## 3、查看perf支持的采样点事件

![image-20231127143742193](image-20231127143742193.png)

不同的架构与CPU类型，所能够支持的采样类型也不同

## 4、对perf提升权限

如果这个时候使用`perf`直接执行任何监控CPU的行为，可能会出现以下报错

（注：可能会报错显示权限不足，也可能不会。如果不会的，可以跳过此步骤，直接进入下一步）

![image-20231127144921891](image-20231127144921891.png)

这说明`perf`权限不足，我们需要对perf工具进行提升权限的操作

```shell
sysctl -w kernel.perf_event_paranoid=1
```

![image-20231127145102317](image-20231127145102317.png)

并且给`perf`文件也提高权限

```shell
chmod u+s $(which perf)
```

![image-20231127145610153](image-20231127145610153.png)

## 5、通过perf工具，抓取事件数据

命令如下：

```shell
perf record -a -g -e <event_name(从list中选择)> -a -- sleep <time>
```

其中，`<event_name>`是采样事件类型，请从第3步的 perf list 中选择，并填入你要采样的事件类型，`<time>`是采样时间，填入你想采样的时长，`-g`参数表示让`perf`记录当前堆栈信息，以便后续操作 

假如我们想要在60秒内采集system_time的数据并进行分析，可执行以下命令，随后等待60秒让`perf`采样完毕

```shell
perf record -e cpu-clock -a -- sleep 60
```

如果和下图返回的一样，即表示执行成功。执行`ls`查看目录下的文件，可看到，当前目录下已经生成了`perf.data`文件

```shell
ls
```

![image-20231127171759671](F:\OpenCloudOS\2023比赛\ON CPU TIME分析\image-20231127171759671.png)

这个时候，我们也直接执行下面的命令，直接查看生成的`data`采样数据

```shell
perf report -n --stdio
```

![image-20231127172033308](F:\OpenCloudOS\2023比赛\ON CPU TIME分析\image-20231127172033308.png)

但是这样看也太抽象了，所以，我们需要进一步，将其转换为可视化的火焰图文件

## 6、安装FlameGraph火焰图工具

使用`git`克隆`FlameGraph`的仓库，以便使用`FlameGraph`工具

```shell
 git clone https://github.com/brendangregg/FlameGraph.git
```

![image-20231127153654753](image-20231127153654753.png)

## 7、生成火焰图

执行下列命令，先将 `perf.data` 文件转换为可用于生成火焰图的堆栈跟踪

```shell
perf script | FlameGraph/stackcollapse-perf.pl > out.perf-folded
```

![image-20231127153540745](image-20231127153540745.png)

再执行下面的命令，将堆栈生成火焰图`svg`文件

```shell
FlameGraph/flamegraph.pl out.perf-folded > flamegraph.svg
ls
```

即可发现，目录下已经生成的火焰图的`svg`文件

![image-20231127155425558](image-20231127155425558.png)

可以使用以下命令，在文件管理器中打开`root`用户所在路径，即可发现并打开查看火焰图文件

```shell
nautilus
```

![image-20231127173643083](image-20231127173643083.png)

![image-20231127173756841](image-20231127173756841.png)

