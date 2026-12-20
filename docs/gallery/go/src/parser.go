package parser

type Parser struct{}

func (p Parser) parseName() string {
    return token()
}

func token() string {
    return "name"
}
