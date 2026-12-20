public protocol Reading { func read(value: Int) -> Int }
public struct Reader: Reading {
    public init() {}
    @inline(never) public func read(value: Int) -> Int { value + 1 }
}
@inline(never) public func increment(_ n: Int) -> Int { n + 2 }
public func demo(_ n: Int) -> Int {
    let reader = Reader()
    return increment(reader.read(value: n))
}
